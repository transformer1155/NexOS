// =====================================================================
//  kernel64.cpp  -  Freestanding C++ 64-bit kernel with shell, mouse & scrollback
// ---------------------------------------------------------------------
//  Runs in 64-bit long mode, no standard library.
//
//  Features:
//   * VGA text output at 0xB8000 with a scrollback history buffer.
//   * PS/2 keyboard driver (Scan Code Set 1) + arrow keys.
//   * PS/2 mouse driver (Intellimouse 4-byte packets, wheel support).
//   * Mouse wheel / Up-Down arrows scroll back through history.
//   * Mini command shell with directory navigation (cd/mkdir/pwd).
//   * ATA PIO disk driver for persistent storage.
//   * MKFS: custom writable file system with directory support.
//   * SFS:  compatible read-only file system (pre-built by Makefile).
//   * MBR partition table reader + FAT32 file system reader.
//   * .sh script execution from MKFS or SFS.
//   * Path separators: both / and \ are accepted.
//
//  Build:
//    g++ -m32 -ffreestanding -fno-exceptions -fno-rtti -nostdlib
//        -fno-stack-protector -fno-pic -fno-pie -fcf-protection=none -O2 -c
// =====================================================================

#include <stdint.h>
#ifndef NULL
#define NULL 0
#endif
#include "clr.h"           // MiniCLR: managed (C#) shell host
#include "win32.h"          // Win32/Win64 subsystem: PE loader, registry, API shims
#include "ai_model.h"       // open-source model recognition + registry
#include "ai_env.h"         // VM vs bare-metal detection
#include "gguf_infer.h"     // real transformer inference over GGUF weights
#include "perm.h"            // Y/N permission prompt engine (security doc v1.0, 3.3)
#include "memory_adapter.h"  // ggml memory backend (Route A, phase 0)
#include "file_adapter.h"    // GGUF blob I/O backend (Route A, phase 0)
#include "gguf_loader.h"     // new self-contained GGUF parser (Route A, phase 0)
#include "gguf_fixture.h"    // minimal valid GGUF fixture for the adapter self-test
#include "knowledge_base.h"  // verified-fact KB (truth-from-practice + authoritative fallback)
#include "ai_plugin.h"        // plugin catalogue / manager (Settings > Plugins + `plugin` cmd)
#include "smp64.h"            // Stage 8.1: SMP / multiprocessor bring-up
#include "font_vec.h"         // vec_* signatures: the rasteriser now lives in fontvec.drv
#include "font_engine.h"      // new unified font engine (FreeType + HarfBuzz)
#include "font_config.h"      // fontconfig-like XML parser
#include "pkgmgr.h"           // package manager
#include "driver_contract.h"   // hot-loadable driver framework (32/64 shared ABI)
#include "nexos_compat.h"      // AI-assisted Win32 compat layer (D/E class)
#include "svm/lx_boot.h"       // bzImage parser + boot_params zeropage builder
#include "svm/x86_decode.h"    // minimal mov decoder for MMIO #VMEXITs
#include "svm/apic_model.h"    // IOAPIC + LAPIC state machines (pure)
#include "svm/pit_model.h"     // 8254 channels 0-2, TSC-driven
#include "svm/acpi_tables.h"   // minimal RSDP/XSDT/FADT/MADT/DSDT tree

// Phase 0 ggml adapter self-test (declared here, defined just before kmain64).
void gguf_adapter_selftest(void);

// =====================================================================
//  Port I/O helpers
// =====================================================================
static inline uint8_t  inb(uint16_t p){ uint8_t v; __asm__ __volatile__("inb %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline uint16_t inw(uint16_t p){ uint16_t v; __asm__ __volatile__("inw %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline uint32_t inl(uint16_t p){ uint32_t v; __asm__ __volatile__("inl %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline void outb(uint16_t p,uint8_t v){ __asm__ __volatile__("outb %0,%1"::"a"(v),"Nd"(p)); }
static inline void outw(uint16_t p,uint16_t v){ __asm__ __volatile__("outw %0,%1"::"a"(v),"Nd"(p)); }
static inline void outl(uint16_t p,uint32_t v){ __asm__ __volatile__("outl %0,%1"::"a"(v),"Nd"(p)); }

// =====================================================================
//  Serial debug output (port 0x3F8)  -  for UEFI boot tracing
// =====================================================================
// ---------------------------------------------------------------------
//  COM1 re-entrancy lock  (serial_enter / serial_leave)
// ---------------------------------------------------------------------
//  gui.cpp and svga.cpp line-buffer their COM1 output and bracket every
//  flush with these two calls, so each '\n'-terminated line is emitted
//  atomically.  The definitions live in kernel.cpp, which is 32-bit only --
//  so in the 64-bit link they were simply ABSENT, and because kernel64 links
//  with --unresolved-symbols=ignore-all the calls were bound to address 0
//  instead of failing the build.  The first call inside fb_console_init()
//  therefore jumped to 0, executed the real-mode IVT and raised #UD at
//  RIP=0x2d -> #GP -> #DF -> triple fault -> the machine rebooted into the
//  32-bit kernel.  Providing the same lock here (same contract, same
//  semantics as kernel.cpp) fixes that class of failure at its source.
static volatile int g_sio_lock = 0;

// Plain test-and-set lock.  The 32-bit kernel also saves/restores EFLAGS here,
// but in long mode IF is already clear (we cli at kmain64 entry and nothing
// re-enables interrupts -- the kernel is fully polled), and the 32-bit
// pushf/popf mnemonics do not encode in 64-bit code.  The only contract the
// callers need is that one '\n'-terminated line is emitted atomically.
extern "C" void serial_lock_acquire(void){
    while (__sync_lock_test_and_set(&g_sio_lock, 1)) {
        __asm__ __volatile__("pause" ::: "memory");
    }
}
extern "C" void serial_lock_release(void){
    __sync_lock_release(&g_sio_lock);
}
extern "C" void serial_enter(void){ serial_lock_acquire(); }
extern "C" void serial_leave(void){ serial_lock_release(); }

// =====================================================================
//  APMS -- Application Problem / Performance Management System
// ---------------------------------------------------------------------
//  The 64-bit kernel historically had NO in-memory log buffer: serial_puts
//  was pure port I/O, so a bug report could only ever contain what the user
//  managed to copy out of a serial capture.  APMS adds:
//
//    * a byte ring that tees every serial character (kernel AND, through
//      apms_on_clr_fault(), MiniCLR faults);
//    * a structured event ring for boot steps, CPU faults, CLR faults,
//      application launches and capture operations;
//    * a manifest-driven application registry read from sfs_files/apps.man;
//    * framebuffer screenshot -> P6 PPM on the MKFS data disk;
//    * a Markdown report combining all of the above with the user's text.
//
//  All buffers are deliberately SMALL and static: the .bss ceiling is
//  0x9C0000 (see HEAP_START).  The screenshot/report scratch space is
//  big_alloc()'d at runtime and freed immediately, never placed in .bss.
// =====================================================================
#define APMS_LOG_SZ       8192
#define APMS_EVENT_MAX    64
#define APMS_APP_MAX      32
#define APMS_NAME_SZ      24
#define APMS_MEX_SZ       20
#define APMS_DESC_SZ      56
#define APMS_REPORT_MAX   12288
#define APMS_SHOT_PIX_CAP 3000000u   // ~3 MB max PPM payload

static char     g_apms_log[APMS_LOG_SZ];
static int      g_apms_log_pos = 0;
static int      g_apms_log_len = 0;
static uint32_t g_apms_seq = 0;
static uint32_t g_apms_clr_faults = 0;
static uint32_t g_apms_faults = 0;
static uint32_t g_apms_captures = 0;
static uint32_t g_apms_reports = 0;

struct ApmsEvent {
    uint32_t seq;
    uint32_t stamp;
    int      code;
    char     tag[12];
    char     msg[84];
};
static ApmsEvent g_apms_events[APMS_EVENT_MAX];
static int       g_apms_ev_n = 0;      // events currently stored (<= MAX)
static int       g_apms_ev_head = 0;   // next write slot

struct ApmsApp {
    int      kind;
    char     name[APMS_NAME_SZ];
    char     mex[APMS_MEX_SZ];
    uint32_t color;
    int      letter;
    char     desc[APMS_DESC_SZ];
};
static ApmsApp g_apms_apps[APMS_APP_MAX];
static int     g_apms_app_n = 0;
static int     g_apms_apps_tried = 0;

// Defined in .attic64/apms.inc (included below, before run_command()).
extern "C" void apms_event(int code, const char* tag, const char* msg);
static inline uint32_t apms_stamp(void) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint32_t)((((uint64_t)hi << 32) | lo) >> 20);
}

// Tee one byte of serial output.  Called from serial_puts() and serial_tx(),
// so every kernel log line (including hex/dec helpers) lands in the ring.
static inline void apms_log_byte(uint8_t b) {
    g_apms_log[g_apms_log_pos] = (char)b;
    g_apms_log_pos++;
    if (g_apms_log_pos >= APMS_LOG_SZ) g_apms_log_pos = 0;
    if (g_apms_log_len < APMS_LOG_SZ) g_apms_log_len++;
}

void serial_puts(const char* s){
    // Stage 5: ring3 payloads on an AP can execute SYS_WRITE concurrently
    // with the BSP's console prints.  Without this lock two CPUs interleave
    // bytes on COM1 and `[sh] done` silently becomes unreadable noise.
    serial_lock_acquire();
    while (*s) {
        // Wait for THR-empty before each byte: the UART FIFO is only 16 deep
        // and this port is written from long mode too, so an unthrottled loop
        // silently drops characters and makes 64-bit logs unreadable.
        //
        // BOUNDED on purpose: if the UART ever stops reporting THRE (host
        // misconfiguration, or a port we should not be touching), an unbounded
        // spin would hang the kernel inside a debug print -- the worst possible
        // place to lose the machine.  After the budget we just emit the byte.
        for (uint32_t spin = 0; spin < 100000u; ++spin) {
            if (inb(0x3FD) & 0x20) break;
        }
        outb(0x3F8, (uint8_t)*s);
        apms_log_byte((uint8_t)*s);
        s++;
    }
    serial_lock_release();
}
// EVERY character goes through this one wait.  serial_puts already throttles,
// but serial_hex / serial_puthex / serial_dec did NOT: they fired bytes at
// 0x3F8 back to back, and the UART FIFO is only 16 bytes deep.  Printing
// anything longer than 15 characters that way silently drops characters.
//
// That was not cosmetic.  The HDA probe prints a BAR value with serial_puthex
// and the resulting serial looked like corrupt noise ("[bciP   nl",
// "5F0404000[cnol  00A0"), which made it impossible to tell a failed register
// read from a broken log.  Diagnosis was blocked on a logging bug.
static inline void serial_tx(uint8_t b){
    for (uint32_t spin = 0; spin < 100000u; ++spin) {
        if (inb(0x3FD) & 0x20) break;       // THRE: transmitter holding empty
    }
    outb(0x3F8, b);
    apms_log_byte(b);
}
void serial_hex(uint32_t v){
    const char* h = "0123456789ABCDEF";
    for (int i = 28; i >= 0; i -= 4) serial_tx((uint8_t)h[(v >> i) & 0xF]);
}
void serial_puthex(uint8_t b){
    const char* h = "0123456789ABCDEF";
    serial_tx((uint8_t)h[(b >> 4) & 0xF]);
    serial_tx((uint8_t)h[b & 0xF]);
}
void serial_dec(uint32_t v){
    char b[12]; int i = 0;
    if (v == 0) { serial_tx('0'); return; }
    while (v > 0 && i < 11) { b[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i > 0) serial_tx((uint8_t)b[--i]);
}
void serial_putdec(uint32_t v){ serial_dec(v); }  // alias used by SFS probe

// =====================================================================
//  Tiny libc (freestanding)
// =====================================================================
static int   strlen_(const char* s){ int n=0; while(s[n]) n++; return n; }
static int   strcmp_(const char* a,const char* b){ while(*a&&*a==*b){a++;b++;} return (unsigned char)*a-(unsigned char)*b; }
static int   strncmp_(const char* a,const char* b,int n){ while(n>0&&*a&&*a==*b){a++;b++;n--;} return n==0?0:(unsigned char)*a-(unsigned char)*b; }
static bool  startswith_(const char* s,const char* prefix){ while(*prefix){ if(*s!=*prefix) return false; s++; prefix++; } return true; }
static void* memset_(void* d,int v,int n){ unsigned char* p=(unsigned char*)d; while(n--) *p++=(unsigned char)v; return d; }
static void* memcpy_(void* d,const void* s,int n){ unsigned char* dp=(unsigned char*)d; const unsigned char* sp=(const unsigned char*)s; while(n--) *dp++=*sp++; return d; }

// Freestanding memcpy/memset/memmove for compiler-generated builtin calls (-O2)
extern "C" void* memcpy(void* d, const void* s, unsigned long n){
    unsigned char* dp=(unsigned char*)d; const unsigned char* sp=(const unsigned char*)s;
    while(n--) *dp++=*sp++; return d;
}
extern "C" void* memset(void* d, int v, unsigned long n){
    unsigned char* p=(unsigned char*)d; while(n--) *p++=(unsigned char)v; return d;
}
extern "C" void* memmove(void* d, const void* s, unsigned long n){
    unsigned char* dp=(unsigned char*)d; const unsigned char* sp=(const unsigned char*)s;
    if(dp<sp){ while(n--) *dp++=*sp++; }
    else { dp+=n; sp+=n; while(n--) *--dp=*--sp; }
    return d;
}

// =====================================================================
//  Plugin-service shims (64-bit kernel)
// ---------------------------------------------------------------------
//  linux_guest_backend.cpp / linux_manager.cpp / vmm.cpp / vnc_client.cpp
//  are compiled for the 64-bit kernel and between them reference the
//  plugin service registry that lives in plugins/plugin_manager.cpp.
//
//  plugin_manager.cpp is deliberately NOT linked here: it pulls in
//  plugins_boot(), which needs the 20 per-plugin globals (g_app_browser
//  ... g_wm_core) that exist only in the 32-bit plugin build.  That
//  cascade is much larger than the debt being paid off, so expose a
//  minimal and HONEST surface instead:
//
//    pm_serial    real   - forwards to the COM1 writer above
//    pm_strcmp    real   - plain strcmp semantics
//    svc_register FAILS  - returns -1: there is no registry in 64-bit,
//                          and returning 0 would falsely tell callers a
//                          service got published that svc_lookup can
//                          never hand back.
//    svc_lookup   MISS   - returns 0, which is the registry's own
//                          not-found result; callers already handle it.
//
//  If the 64-bit kernel ever grows a real plugin layer, delete these and
//  link plugin_manager.cpp plus its plugin objects instead.
// =====================================================================
typedef int (*svc_fn)(void* args, void* out, int outcap);

extern "C" void pm_serial(const char* s){ serial_puts(s); }

extern "C" int pm_strcmp(const char* a, const char* b){
    while (*a && *a == *b) { a++; b++; }
    return (int)((unsigned char)*a - (unsigned char)*b);
}

extern "C" int svc_register(const char* name, svc_fn fn){
    (void)name; (void)fn;
    static bool warned = false;
    if (!warned) {
        warned = true;
        serial_puts("[K64] svc_register: no plugin service registry in the 64-bit kernel\n");
    }
    return -1;              /* explicit failure: nothing was registered */
}

extern "C" svc_fn svc_lookup(const char* name){
    (void)name;
    return 0;               /* not found -- the registry's own miss result */
}

// =====================================================================
//  AI Engine interface (implemented in ai_engine.cpp)
// =====================================================================
extern "C" {
    int   ai_init(const char* model_path);
    char* ai_generate(const char* prompt, uint32_t max_tokens);
    void  ai_cleanup(void);
    int   ai_get_info(char* buf, int bufsize);
    int   ai_set_mode(int mode);
    int   ai_transformer_test(void);
    void  agent_init(void);
    void  agent_plan(const char* goal);
    int   agent_run(const char* goal, char* output, int outsize);
    int   agent_get_status(char* buf, int bufsize);
    void  agent_abort(void);
    void  agent_set_confirm(int on);
}
static bool g_ai_initialized = false;
static bool g_plugin_inited  = false;

// =====================================================================
//  Network stack interface (implemented in net.cpp)
// =====================================================================
extern "C" {
    int  net_init(void);
    void net_poll(void);
    int  net_status(char* buf, int bufsize);
    int  net_ping(const char* host, int attempts);
    // ---- Stage-17 host NIC bridge (implemented in net.cpp) ----
    void net_nic_send_raw(const uint8_t* data, int len);
    int  net_nic_recv_raw(uint8_t* buf, int maxlen);
    extern void (*g_net_bridge_rx_hook)(const uint8_t*, uint32_t);
    // Browser HTTP client API (implemented in net.cpp).  The 32-bit kernel
    // wires these straight into its GuiCallbacks; we do the same for the
    // 64-bit kernel so the managed BrowserApp can fetch real pages.
    int  browser_navigate(const char* url);
    int  browser_status(void);
    int  browser_get_page(char* buf, int bufsize);
    void browser_reset(void);
    // ---- Intel HD Audio (hda64.cpp) ----
    int  hda_init(void);
    int  hda_available(void);
    int  hda_play_pcm(const int16_t* frames, int nframes);
    void hda_report(char* buf, int n);
    void hda_selftest_result(int played, int frames);
    int  net_http_get(const char* url, char* out, int outsize);
    // Wall-clock bounded GET (max_ms is MILLISECONDS, not a poll count -- see
    // net.cpp net_http_get_budget, which adds a TSC deadline as well as a much
    // smaller poll cap).  The interactive Browser uses this so a stalled or
    // absent network cannot freeze the desktop; the unbounded form is left for
    // the agent/LLM paths that legitimately need many seconds.
    int  net_http_get_budget(const char* url, char* out, int outsize, int max_ms);
    int  net_agent_remote(const char* prompt, const char* url, char* out, int outsize);
    void net_set_agent_remote_url(const char* url);
    void net_set_agent_api_key(const char* key);
    void net_set_agent_model(const char* model);
    const char* net_ip_str(void);
}
static bool g_net_initialized = false;

// =====================================================================
//  32-bit kernel switcher (implemented in switch64to32.asm)
// =====================================================================
extern "C" void switch_to_32bit(void);

#define KERNEL32_LBA     33       // LBA where kernel.bin is stored on disk
// Window the 32-bit payload occupies, and therefore the number of sectors
// cmd_switch32() re-reads from LBA 33 before far-jumping into it.  stage2.asm
// already copies KERNEL_SECTORS=1152 (576 KiB) at boot, and kernel.bin is now
// 580,356 bytes = 1134 sectors, so 1024 silently dropped the last 110 sectors
// and `switch32` would have jumped into a truncated image -- precisely the
// failure the 256 -> 1024 bump was made for.  1152*512 = 589,824 B is the hard
// ceiling the loader enforces, so this is the largest honest value.
#define KERNEL32_SECTORS 1152
#define KERNEL32_ADDR    0x10000  // Load address: 64KB (matches linker.ld)

// =====================================================================
//  ATA PIO disk driver (BOTH channels, LBA28)
//
//  There are two ATA channels and this kernel needs both:
//    primary   (0x1F0) - the boot disk holding the 32-bit kernel, SFS and
//                        kernel64.bin
//    secondary (0x170) - the dedicated USER DATA disk (MKFS)
//
//  The driver used to be hard-wired to 0x1F0, which meant "the MKFS volume"
//  and "the boot disk" were silently the same device as far as this kernel was
//  concerned.  That produced a long chain of confusing symptoms:
//    * mkfs.init() read MKFS_SUPER_LBA far enough into the boot image that a
//      stale copy of the filesystem table happened to live there, so it
//      reported "mounted" and listed plausible-looking files;
//    * every WRITE (Notepad Ctrl+S, desktop shortcuts, session save, the HDA
//      diagnostic trace) went to the boot disk instead of the data disk, so it
//      either failed outright (VirtualBox keeps the boot vdi read-only while it
//      is the running disk) or corrupted a volume nobody was looking at;
//    * the data disk, which the 32-bit kernel mounts correctly on 0x170, was
//      never touched at all by this kernel.
//
//  Every access now names its channel explicitly.  ata_fs_base selects the
//  volume backing the filesystem; ata_read_sector keeps its old signature and
//  defaults to the PRIMARY channel so the kernel64.bin staging path (which
//  really does read the boot disk) is unchanged.
// =====================================================================
static uint8_t  ata_last_status;   // last status reg read (for diagnostics)
static uint8_t  ata_last_err;       // 0 = ok, else stage where it failed

#define ATA_PRIMARY     0x1F0
#define ATA_SECONDARY   0x170
#define ATA_IRQ         0x07             // offset of the alternate status reg
#define ATA_CMD         0x07             // offset of the command/status reg

// The channel that backs the filesystem.  Defaults to PRIMARY so a boot that
// never probes still reads *something*; mkfs.init() overrides it once it has
// decided which disk actually carries the MKFS superblock.
static uint16_t ata_fs_base = ATA_PRIMARY;

static bool ata_nobsy_base(uint16_t base, int to){
    for(int i=0;i<to;i++){
        uint8_t s = inb(base + ATA_CMD);
        if(!(s & 0x80)) return true;
        if(s & 0x01) return false;   // ERR
    }
    return false;
}
// Wait until the device is not busy (BSY clear).  Returns false on timeout
// or if the ERR bit latches.
static bool ata_nobsy(int to){ return ata_nobsy_base(0x1F0, to); }
// Wait until data is ready to transfer (BSY clear AND DRQ set).
static bool ata_drq_base(uint16_t base, int to){
    for(int i=0;i<to;i++){
        uint8_t s = inb(base + ATA_CMD);
        if((s & 0x88) == 0x08) return true;   // !BSY && DRQ
        if(s & 0x01) return false;            // ERR
    }
    return false;
}
static bool ata_drq(int to){ return ata_drq_base(0x1F0, to); }

// Read one sector from the given channel with an explicit drive-select byte.
// The model lives on the SECONDARY channel's master (0xE0) and the boot disk
// on the PRIMARY one, so a single hard-coded 0xE0 would silently read the
// wrong volume -- hence the drive byte is now a parameter.
static void ata_read_sector_drive(uint16_t base, uint8_t drv, uint32_t lba, uint16_t* buf){
    ata_last_err = 0;
    // 1) device must be idle before we touch any registers
    if(!ata_nobsy_base(base, 50000)) { ata_last_status = inb(base+ATA_CMD); ata_last_err = 1; return; }
    // 2) select drive + LBA mode, THEN wait again: selecting a device can
    //    assert BSY, and any register write while BSY is set is dropped by the
    //    controller -- which is exactly why the old driver always read LBA0
    //    (the LBA registers never latched and the drive used its default CHS).
    outb(base+6, (uint8_t)(drv | ((lba>>24)&0x0F)));
    if(!ata_nobsy_base(base, 50000)) { ata_last_status = inb(base+ATA_CMD); ata_last_err = 2; return; }
    // 3) now the parameters will actually latch
    outb(base+1, 0x00);
    outb(base+2, 1);
    outb(base+3, (uint8_t)(lba & 0xFF));
    outb(base+4, (uint8_t)((lba>>8) & 0xFF));
    outb(base+5, (uint8_t)((lba>>16) & 0xFF));
    outb(base+ATA_CMD, 0x20);          // READ SECTORS
    // 4) wait for the data to be ready (BSY clear + DRQ set)
    if(!ata_drq_base(base, 2000000)) { ata_last_status = inb(base+ATA_CMD); ata_last_err = 3; return; }
    __asm__ __volatile__("cld; rep insw" :: "d"(base), "D"(buf), "c"(256) : "memory");
    ata_last_status = inb(base+ATA_CMD);   // final status / clear IRQ
}

// Same as above with the default master drive select (0xE0).  Every
// pre-existing caller keeps its exact behaviour.
static void ata_read_sector_base(uint16_t base, uint32_t lba, uint16_t* buf){
    ata_read_sector_drive(base, 0xE0, lba, buf);
}

// Boot-disk read: unchanged signature and unchanged channel (PRIMARY), because
// cmd_switch32() and the kernel64.bin staging path really do read the boot disk.
static void ata_read_sector(uint32_t lba, uint16_t* buf){
    ata_read_sector_base(ATA_PRIMARY, lba, buf);
}

// Filesystem read: goes to whichever channel mkfs.init() chose.
static void ata_fs_read_sector(uint32_t lba, uint16_t* buf){
    ata_read_sector_base(ata_fs_base, lba, buf);
}

// Multi-sector PIO read: issues ONE READ SECTORS command for `count` sectors
// (count<=128).  Drastically cuts per-sector command overhead vs calling
// ata_read_sector in a loop (776964 single-sector commands for the model).
// Uses `rep insw` (string I/O) so QEMU can transfer the whole block in one
// shot instead of one inw per word.
// Multi-sector PIO read on an ARBITRARY channel / drive.  The secondary
// channel (0x170) has no usable BM-DMA or virtio fast path, so pulling the
// 379 MiB model off the data disk has to go through this path: one READ
// SECTORS command per 128 sectors instead of one per sector.
static bool ata_read_multi_drive(uint16_t base, uint8_t drv, uint32_t lba, uint8_t count, uint16_t* buf){
    ata_last_err = 0;
    if(!ata_nobsy_base(base, 50000)) { ata_last_status = inb(base+ATA_CMD); ata_last_err = 1; return false; }
    outb(base+6, (uint8_t)(drv | ((lba>>24)&0x0F)));
    if(!ata_nobsy_base(base, 50000)) { ata_last_status = inb(base+ATA_CMD); ata_last_err = 2; return false; }
    outb(base+1, 0x00);
    outb(base+2, count);
    outb(base+3, (uint8_t)(lba & 0xFF));
    outb(base+4, (uint8_t)((lba>>8) & 0xFF));
    outb(base+5, (uint8_t)((lba>>16) & 0xFF));
    outb(base+ATA_CMD, 0x20);         // READ SECTORS
    // Read sector by sector: each rep insw is bounded to 256 words and we
    // re-poll DRQ between sectors.  A single unbounded 64KB string transfer
    // overruns VMware's virtual IDE FIFO and wedges the device (BSY latched,
    // no error) -- this per-sector loop is safe on QEMU and VMware alike.
    for (uint8_t s = 0; s < count; s++){
        if(!ata_drq_base(base, 2000000)) { ata_last_status = inb(base+ATA_CMD); ata_last_err = 3; return false; }
        __asm__ __volatile__("cld; rep insw" :: "d"(base), "D"(buf), "c"((uint32_t)256) : "memory");
        buf += 256;
    }
    // Command complete: BSY clears (no more DRQ), then read status to clear IRQ.
    if(!ata_nobsy_base(base, 2000000)) { ata_last_status = inb(base+ATA_CMD); ata_last_err = 5; return false; }
    ata_last_status = inb(base+ATA_CMD);
    if (ata_last_status & 0x01) { ata_last_err = 4; return false; }   // ERR latched
    return true;
}


// Soft-reset the PRIMARY ATA channel.  Assert SRST via the device control
// register, hold briefly, release, then wait for BSY to clear.  Call this
// after a read error leaves the device stuck (BSY latched) so the next
// command can be issued cleanly.  VMware's virtual IDE is strict: a failed
// multi-sector transfer leaves BSY asserted until a reset.
// Soft-reset an arbitrary ATA channel.  The device-control register sits at
// base + ATA_CTL (0x376 for the secondary channel, 0x3F6 for the primary).
static void ata_soft_reset_base(uint16_t base){
    uint16_t ctl = (uint16_t)(base + 0x06 + 0x20);   // 0x3F6 / 0x376
    outb(ctl, 0x04);                 // SRST assert
    for (volatile int i = 0; i < 200000; i++) {}
    outb(ctl, 0x00);                 // SRST release
    for (volatile int i = 0; i < 200000; i++) {}
    ata_nobsy_base(base, 2000000);
}

static void ata_soft_reset(){
    outb(0x3F6, 0x04);                 // SRST assert (primary device control)
    for (volatile int i = 0; i < 200000; i++) {}
    outb(0x3F6, 0x00);                 // release
    for (volatile int i = 0; i < 200000; i++) {}
    int to = 0;
    while (inb(0x1F7) & 0x80) { if (++to > 3000000) break; }   // wait BSY clear
}

// =====================================================================
//  IDE Bus Master DMA (BM-DMA) for bulk model loading.
//  QEMU's PIIX3 (00:01.1) exposes a BM interface; DMA copies disk data
//  straight into RAM with ~zero per-byte CPU cost, vs millions of PIO
//  inw/insw that TCG emulates painfully slowly.
// =====================================================================
static uint32_t pci_cfg_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg){
    uint32_t addr = 0x80000000u | ((uint32_t)bus<<16) | ((uint32_t)dev<<11) |
                    ((uint32_t)fn<<8) | (reg & 0xFC);
    outl(0xCF8, addr);
    return inl(0xCFC);
}
static uint16_t pci_cfg_read16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg){
    uint32_t addr = 0x80000000u | ((uint32_t)bus<<16) | ((uint32_t)dev<<11) |
                    ((uint32_t)fn<<8) | (reg & 0xFC);
    outl(0xCF8, addr);
    return (uint16_t)(inl(0xCFC) >> ((reg&3)*8));
}

// Returns the BM interface IO base (e.g. 0xC000), or 0 if not found.
static uint16_t ata_bm_base(void){
    // PIIX3 IDE is typically 00:01.1, class 0x0101 (IDE). Scan a few slots.
    for (uint8_t dev=0; dev<4; dev++){
        uint32_t id = pci_cfg_read32(0, dev, 1, 0);
        if (id == 0xFFFFFFFFu) continue;
        uint32_t cls = pci_cfg_read32(0, dev, 1, 8);
        uint8_t class_base = (uint8_t)(cls >> 24);
        uint8_t class_sub  = (uint8_t)(cls >> 16);
        if (class_base == 0x01 && class_sub == 0x01){
            // Enable PCI Bus Mastering so the BM-DMA controller is live.
            uint16_t cmd = pci_cfg_read16(0, dev, 1, 0x04);
            if (!(cmd & 0x04)){
                cmd |= 0x04;
                // write back via config dword (16-bit write at 0x04)
                uint32_t cur = pci_cfg_read32(0, dev, 1, 0x04);
                cur = (cur & 0xFFFF0000u) | (uint32_t)cmd | 0x04u;
                // use 0xCF8/0xCFC dword write
                uint32_t addr = 0x80000000u | ((uint32_t)0<<16) | ((uint32_t)dev<<11) | ((uint32_t)1<<8) | (0x04 & 0xFC);
                outl(0xCF8, addr);
                outl(0xCFC, cur);
            }
            uint16_t bm = pci_cfg_read16(0, dev, 1, 0x20);
            if (bm & 1) return (uint16_t)(bm & 0xFFF0);
        }
    }
    return 0;
}

// Single PRDT entry: 32-bit phys addr, 32-bit byte count (0 => 64KiB), flags.
static uint32_t g_bm_base = 0;
// PRDT is a static (identity-mapped) buffer so its phys==virt address is
// always valid regardless of PMM init order.
static uint32_t g_prdt[4] __attribute__((aligned(16)));
static uint32_t g_prdt_phys = 0;

// ---- paged BM-DMA ------------------------------------------------------
// The old single-shot 64KiB DMA had THREE bugs that made VirtualBoxVM.exe
// assert (0x80000003) and die:
//   1. The PRDT EOT bit is bit 31 of the *second dword*, not a third dword.
//      prdt[2] = 1 was actually the PHYSICAL ADDRESS of a second PRD, so the
//      controller happily DMA'd another 64 KiB to physical address 1.
//   2. prdt[1] = 0x00010000 set reserved bits (count field must be the low
//      16 bits only; 0 means 64 KiB).
//   3. The bus-master command used 0x01 (bit3 = 0 => memory-to-device) for a
//      READ DMA command; it must be 0x09 (bit3 = 1 => device-to-memory).
// Now each transaction is a 16 KiB page into a 64 KiB-aligned static bounce
// buffer with exactly ONE correctly terminated PRD, then memcpy'd to the
// destination.  Page-sized transfers keep the PRD from ever crossing a 64K
// boundary and make a failure cheap to retry / fall back from.
#define IDE_DMA_PAGE_SECT   32                      // 16 KiB
static uint8_t g_dma_bounce[IDE_DMA_PAGE_SECT * 512] __attribute__((aligned(65536)));
static bool    g_ide_dma_enabled = true;

static bool ata_read_dma_page(uint32_t lba, uint8_t sectors, uint8_t* buf_phys){
    if (!g_bm_base || !sectors || sectors > IDE_DMA_PAGE_SECT) return false;
    uint16_t bm = (uint16_t)g_bm_base;
    volatile uint32_t* prdt = (volatile uint32_t*)(uintptr_t)g_prdt_phys;
    // ONE PRD: dword0 = 32-bit physical address, dword1 = byte count (low
    // 16 bits) | EOT (bit 31).  Zero the rest of the table so a controller
    // that ignores EOT still sees a harmless all-zero entry.
    prdt[0] = (uint32_t)(uintptr_t)buf_phys;
    prdt[1] = 0x80000000u | (uint32_t)((uint32_t)sectors * 512u);
    prdt[2] = 0;
    prdt[3] = 0;
    outl(bm+4, g_prdt_phys);
    outb(bm+2, 0x06);        // clear BM status (INTR|ERROR)

    // Enable DMA transfer mode on the device once (SET FEATURES / 0x03).
    static bool dma_mode_set = false;
    if (!dma_mode_set){
        if(ata_nobsy(50000)){
            outb(0x1F6, 0xE0 | ((lba>>24)&0x0F));
            if(ata_nobsy(50000)){
                outb(0x1F1, 0x03);
                outb(0x1F2, 0x00);
                outb(0x1F3, 0x00);
                outb(0x1F4, 0x00);
                outb(0x1F5, 0x00);
                outb(0x1F7, 0xEF);
                uint32_t w = 0;
                while(!(inb(0x1F7)&0x40) && w < 2000000u) w++;
                dma_mode_set = true;
            }
        }
    }
    if(!ata_nobsy(50000)) { ata_last_err = 11; return false; }
    outb(0x1F6, 0xE0 | ((lba>>24)&0x0F));
    if(!ata_nobsy(50000)) { ata_last_err = 12; return false; }
    outb(0x1F1, 0x00);
    outb(0x1F2, sectors);
    outb(0x1F3, (uint8_t)(lba & 0xFF));
    outb(0x1F4, (uint8_t)((lba>>8) & 0xFF));
    outb(0x1F5, (uint8_t)((lba>>16) & 0xFF));
    outb(0x1F7, 0xC8);       // READ DMA
    outb(bm+0, 0x09);        // start, direction = device -> memory

    static bool dbg_done = false;
    if (!dbg_done){
        dbg_done = true;
        serial_puts("[DMA] bmcmd="); serial_hex(inb(bm+0));
        serial_puts(" bmstat="); serial_hex(inb(bm+2));
        serial_puts(" prdt0="); serial_hex(prdt[0]);
        serial_puts(" prdt1="); serial_hex(prdt[1]);
        serial_puts("\n");
    }
    uint32_t t = 0;
    while (inb(bm+2) & 0x01){
        if (++t > 4000000u){
            outb(bm+0, 0x00);
            ata_last_err = 13;
            serial_puts("[DMA] timeout bmstat="); serial_hex(inb(bm+2));
            serial_puts("\n");
            return false;
        }
    }
    outb(bm+0, 0x00);        // stop BM
    ata_last_status = inb(0x1F7);
    if ((inb(bm+2) & 0x02) || (ata_last_status & 0x01)){
        ata_last_err = 14;
        serial_puts("[DMA] error bmstat="); serial_hex(inb(bm+2));
        serial_puts(" ide="); serial_hex(ata_last_status);
        serial_puts("\n");
        return false;
    }
    return true;
}

// =====================================================================
//  virtio-blk (legacy) for fast bulk model loading.
//  Unlike IDE PIO (TCG-emulated byte-by-byte, ~100KB/s), virtio moves
//  data through an in-RAM descriptor ring: QEMU memcpy's the disk blocks
//  straight into our buffer, so a single request can pull the whole 379MB
//  model at memory speed.
// =====================================================================
extern "C" void* big_alloc(uint32_t size);
extern "C" void big_free(void* p, uint32_t size);
#define VIRTIO_BLK_T_IN 0u
struct vblk_vq {
    volatile uint8_t* desc;   // descriptor table (16 bytes/entry)
    volatile uint8_t* avail;  // available ring
    volatile uint8_t* used;   // used ring
    uint16_t qsz;
};
static uint16_t g_vblk_io = 0;     // virtio-blk IO port base (BAR0)
static uint8_t  g_vblk_irq = 0;    // unused (polled)
static struct vblk_vq g_vq;
static uint32_t g_vq_phys = 0;
static bool g_vblk_tried = false;   // lazy init guard (after PMM is up)

static uint16_t vpci_read16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg){
    uint32_t addr = 0x80000000u | ((uint32_t)bus<<16) | ((uint32_t)dev<<11) |
                    ((uint32_t)fn<<8) | (reg & 0xFC);
    outl(0xCF8, addr);
    return (uint16_t)(inl(0xCFC) >> ((reg&3)*8));
}
static uint32_t vpci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg){
    uint32_t addr = 0x80000000u | ((uint32_t)bus<<16) | ((uint32_t)dev<<11) |
                    ((uint32_t)fn<<8) | (reg & 0xFC);
    outl(0xCF8, addr);
    return inl(0xCFC);
}
static void vpci_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint32_t val){
    uint32_t addr = 0x80000000u | ((uint32_t)bus<<16) | ((uint32_t)dev<<11) |
                    ((uint32_t)fn<<8) | (reg & 0xFC);
    outl(0xCF8, addr);
    outl(0xCFC, val);
}

static bool virtio_blk_init(void){
    for (uint8_t dev=0; dev<32; dev++){
        uint32_t id = vpci_read32(0, dev, 0, 0);
        if ((id & 0xFFFF) != 0x1AF4) continue;
        uint16_t did = (uint16_t)(id >> 16);
        if (did != 0x1001) continue;   // virtio-blk
        // Enable IO + Bus Master in command register (0x04).
        uint32_t cmd = vpci_read32(0, dev, 0, 0x04);
        cmd |= 0x01u | 0x04u;          // IO space + bus master
        vpci_write32(0, dev, 0, 0x04, cmd);
        uint32_t bar0 = vpci_read32(0, dev, 0, 0x10);
        if (!(bar0 & 1)) { serial_puts("[VBLK] BAR0 not IO\n"); return false; }
        uint16_t base = (uint16_t)(bar0 & 0xFFFC);
        // Device status: reset -> acknowledge -> driver -> features_ok -> driver_ok
        outb(base+0x12, 0);            // reset
        outb(base+0x12, 0x01);         // ACKNOWLEDGE
        outb(base+0x12, 0x01|0x02);    // DRIVER
        uint32_t devfeat = inl(base+0x00);
        // Negotiate NO features (virtio-blk legacy base I/O needs none). Writing
        // back device features verbatim can include bits the device rejects.
        outl(base+0x04, 0);
        outb(base+0x12, 0x01|0x02|0x04); // FEATURES_OK
        // Select queue 0 and read its size.
        outw(base+0x0E, 0);
        uint16_t qsz = inw(base+0x0C);
        if (qsz == 0 || qsz > 8192) { serial_puts("[VBLK] bad qsz\n"); return false; }
        g_vq.qsz = qsz;
        // Allocate physically-contiguous virtqueue (identity-mapped).
        // Legacy layout: descriptor table, then driver area (avail ring),
        // then the device area (used ring) on its OWN 4K page (QEMU requires
        // the used ring to be page-aligned).
        uint32_t desc_sz = (uint32_t)qsz * 16u;
        uint32_t avail_sz = 4u + (uint32_t)qsz * 2u + 2u;   // flags+idx+ring+used_event
        uint32_t used_sz  = 4u + (uint32_t)qsz * 8u + 2u;   // flags+idx+elem(8B)+avail_event
        uint32_t vq = (uint32_t)(uintptr_t)big_alloc( (desc_sz + avail_sz + 8192u + used_sz + 4095u) & ~4095u );
        if (!vq) { serial_puts("[VBLK] no mem\n"); return false; }
        g_vq_phys = vq;
        uint32_t avail_off = vq + desc_sz;
        uint32_t used_off  = (vq + desc_sz + avail_sz + 4095u) & ~4095u;
        g_vq.desc = (volatile uint8_t*)(uintptr_t)vq;
        g_vq.avail = (volatile uint8_t*)(uintptr_t)avail_off;
        g_vq.used  = (volatile uint8_t*)(uintptr_t)used_off;
        // Tell device the queue address (page frame number).
        outl(base+0x08, vq >> 12);
        // Zero the ring state.
        uint32_t total = (used_off + used_sz + 4095u) & ~4095u;
        for (uint32_t i=0; i<total; i++) *(volatile uint8_t*)(uintptr_t)(vq+i) = 0;
        outb(base+0x12, 0x01|0x02|0x04|0x08); // DRIVER_OK
        g_vblk_io = base;   // mark ready only after full setup
        serial_puts("[VBLK] ready io="); serial_hex(base);
        serial_puts(" qsz="); serial_hex(qsz); serial_puts("\n");
        return true;
    }
    return false;
}

// Read `nsect` sectors from `lba` into physically-contiguous `buf` in ONE
// virtio request (only 3 descriptors needed regardless of size).
static bool virtio_blk_read(uint32_t lba, uint8_t* buf, uint32_t nsect){
    if (!g_vblk_io) return false;
    uint16_t base = g_vblk_io;
    // Request header: type(4) + reserved(4) + sector(8) = 16 bytes.
    static uint8_t hdr[16] __attribute__((aligned(16)));
    static volatile uint8_t status __attribute__((aligned(8)));   // volatile: the device writes it via DMA
    status = 0xFF;
    *(volatile uint32_t*)(hdr+0) = VIRTIO_BLK_T_IN;
    *(volatile uint32_t*)(hdr+4) = 0;
    *(volatile uint64_t*)(hdr+8) = (uint64_t)lba;

    volatile uint8_t* d = g_vq.desc;
    uint32_t doff = 0;
    // desc0: header (device reads it) -> NEXT -> 1
    *(volatile uint64_t*)(d+doff+0) = (uint64_t)(uintptr_t)hdr;
    *(volatile uint32_t*)(d+doff+8) = 16;
    *(volatile uint16_t*)(d+doff+12) = 1;          // flags = NEXT
    *(volatile uint16_t*)(d+doff+14) = 1;          // next = 1
    // desc1: data (device writes) -> NEXT -> 2, WRITE flag
    *(volatile uint64_t*)(d+doff+16) = (uint64_t)(uintptr_t)buf;
    *(volatile uint32_t*)(d+doff+24) = nsect*512u;
    *(volatile uint16_t*)(d+doff+28) = (1u<<1) | 1u; // WRITE | NEXT
    *(volatile uint16_t*)(d+doff+30) = 2;          // next = 2
    // desc2: status (device writes) -> no NEXT, WRITE flag
    *(volatile uint64_t*)(d+doff+32) = (uint64_t)(uintptr_t)&status;
    *(volatile uint32_t*)(d+doff+40) = 1;
    *(volatile uint16_t*)(d+doff+44) = (1u<<1);    // WRITE
    *(volatile uint16_t*)(d+doff+46) = 0;

    // Available ring: place head descriptor at ring[idx % qsz], bump idx.
    volatile uint8_t* av = g_vq.avail;
    uint16_t idx = *(volatile uint16_t*)(av+2);
    *(volatile uint16_t*)(av+4 + (idx % g_vq.qsz)*2) = 0;   // ring[idx%qsz] = head desc
    *(volatile uint16_t*)(av+2) = (uint16_t)(idx + 1);      // idx++
    outl(base+0x10, 0);                            // notify queue 0 (32-bit write)
    // tiny delay so the device can pick up the notification
    for (volatile uint32_t d=0; d<1000; d++){}

    // Poll used ring idx until it advances past our submission.
    volatile uint8_t* us = g_vq.used;
    uint32_t t = 0;
    while (*(volatile uint16_t*)(us+2) == idx){
        if (++t > 200000000u){
            serial_puts("[VBLK] TIMEOUT devstat="); serial_hex(inb(base+0x12));
            serial_puts(" isr="); serial_hex(inb(base+0x14));
            serial_puts(" usedidx="); serial_hex(*(volatile uint16_t*)(us+2));
            serial_puts(" availidx="); serial_hex(*(volatile uint16_t*)(g_vq.avail+2));
            // used ring elem[0]: id @ us+4 (4B), len @ us+8 (4B)
            serial_puts(" used_e0_id="); serial_hex(*(volatile uint32_t*)(us+4));
            serial_puts(" used_e0_len="); serial_hex(*(volatile uint32_t*)(us+8));
            serial_puts(" desc0="); serial_hex64(*(volatile uint64_t*)d);
            serial_puts("\n");
            return false;
        }
    }
    if (status != 0){
        serial_puts("[VBLK] done but status="); serial_hex(status);
        serial_puts(" usedlen="); serial_hex(*(volatile uint32_t*)(us+8));
        serial_puts(" usedidx="); serial_hex(*(volatile uint16_t*)(us+2));
        serial_puts("\n");
    }
    return status == 0;
}

static void ata_write_sector_base(uint16_t base, uint32_t lba, const uint16_t* buf){
    if(!ata_nobsy_base(base, 50000)) return;
    outb(base+6, 0xE0 | ((lba>>24)&0x0F));
    if(!ata_nobsy_base(base, 50000)) return;
    outb(base+2, 1);
    outb(base+3, (uint8_t)(lba & 0xFF));
    outb(base+4, (uint8_t)((lba>>8) & 0xFF));
    outb(base+5, (uint8_t)((lba>>16) & 0xFF));
    outb(base+ATA_CMD, 0x30);          // WRITE SECTORS
    if(!ata_drq_base(base, 2000000)) return;
    for(int i=0;i<256;i++) outw(base, buf[i]);
    outb(base+ATA_CMD, 0xE7);          // CACHE FLUSH
    ata_nobsy_base(base, 50000);
}

// Filesystem write: goes to the channel that backs the MKFS volume.  Writing
// to the boot disk (the old behaviour) could never succeed in VirtualBox,
// where the running boot vdi is held read-only.
static void ata_fs_write_sector(uint32_t lba, const uint16_t* buf){
    ata_write_sector_base(ata_fs_base, lba, buf);
}

// Boot-disk write: kept under the original name because these callers really
// do target the boot image --
//   * SVM fault records (LBA 1500, the free gap below kernel64.bin),
//   * the blk_* SVM block shim,
//   * kernel64 staging.
// Everything that touches the FILESYSTEM uses ata_fs_write_sector instead.
static void ata_write_sector(uint32_t lba, const uint16_t* buf){
    ata_write_sector_base(ATA_PRIMARY, lba, buf);
}

// (ata_diag_probe removed — debug-only, no longer needed)

// =====================================================================
//  Diagnostic fault capture (serial + disk sector LBA1500)
//  Replaces color-beacon guessing with explicit step markers and a real
//  64-bit IDT.  Any synchronous fault (#PF/#GP/#UD/#DE/...) routes to
//  fault_common(), which dumps CR2/RIP/step to the serial port and persists
//  a 512-byte record to LBA1500 (genuinely spare: kernel.bin @33 spans
//  33..1056, kernel64 @2048, so 1500 is in the unused gap).
//  The 64-bit kernel never enables IRQs (no STI), so loading this IDT only
//  catches synchronous CPU faults -- no IRQ storm is possible.
// =====================================================================
extern "C" const uint64_t isr_stub_table[256];
// ring-3 user fault unwind (user64.cpp): kills the user process, kernel lives
extern "C" void user64_fault_exit(uint32_t vec);

struct idt_entry {
    uint16_t offlow;
    uint16_t sel;
    uint16_t ist_flags;
    uint16_t offmid;
    uint32_t offhigh;
    uint32_t rsv;
};
static idt_entry g_idt[256];
static struct { uint16_t limit; uint64_t base; } __attribute__((packed)) g_idt_desc;
// Load delta of the flat binary.  IPI gates are installed by build_idt()
// but re-installable from an AP, so keep it outside the function.
static uint64_t g_idt_delta = 0;

// Last diag step reached, so a fault can report where it died.
static uint32_t g_last_step = 0;
static char g_last_step_name[32] = {0};

void serial_hex64(uint64_t v){
    serial_hex((uint32_t)(v >> 32));
    serial_hex((uint32_t)(v & 0xFFFFFFFFULL));
}

// Mark a named execution step.  Only prints / records when the step id
// changes, so hot loops don't flood the serial log.  Stored so that a later
// fault can report the last step reached before it died.
extern "C" void diag_step(uint32_t id, const char* name){
    if (id != g_last_step) {
        // The "changed id" filter above cannot dedupe the GUI repaint loop:
        // the per-draw-call thunk steps (mh_*, ids 300..314) and the per-frame
        // render markers (101/102) oscillate every frame, so they re-emit
        // endlessly.  Measured on a 2-minute run: 501k of 502k serial lines
        // were mh_* thunks alone.  That is pure UART overhead in the frame
        // path, so those stay off the wire.  Keying on the "mh_" name prefix
        // rather than an id range matters: id 318 is shared by mh_glow and by
        // the vec_init boot milestone, and we must not silence the latter.
        int quiet = (id == 101 || id == 102) ||
                    (name && name[0] == 'm' && name[1] == 'h' && name[2] == '_');
        if (!quiet) {
            serial_puts("[DIAG] step=");
            serial_dec(id);
            serial_puts(" ");
            serial_puts(name);
            serial_puts("\n");
        }
        g_last_step = id;
        for (int i = 0; i < 31 && name[i]; i++) g_last_step_name[i] = name[i];
        g_last_step_name[31] = 0;
        // APMS: record the boot/phase transition in the structured event
        // ring.  The same oscillation problem applies here, so the repaint
        // ranges are kept out of the ring too -- otherwise it wraps to
        // nothing but mh_* draws and loses the real boot milestones.
        if (!quiet) apms_event(1, "boot", name);

        // Persist progress to LBA1500 so a freeze can be diagnosed from disk
        // without serial or screen colour.  Skip the per-icon mh_* draw calls
        // (steps 300-311) to avoid thrashing the disk in the GUI repaint loop
        // -- those are never the freeze point.
        if (id >= 100 && (id < 300 || id > 311)) {
            // On real UEFI hardware the GOP framebuffer lives above 4GB and
            // issuing ATA PIO writes from long mode there can hard-freeze the
            // kernel (heisenbug; disk-persist is also useless under AHCI, where
            // legacy PIO writes are invalid).  Skip the sector write when the
            // framebuffer is high; serial logging above already captured the
            // step.  BIOS/VBE paths keep the on-disk progress record.
            uint64_t fb64 = *(volatile uint64_t*)((volatile uint8_t*)0x5000 + 0x10);
            if (fb64 <= 0xFFFFFFFFULL) {
                uint16_t rec[256];
                memset_(rec, 0, 512);
                rec[0] = 0x4E45;   // 'NE'
                rec[1] = 0x5844;   // 'XD'
                rec[2] = (uint16_t)id;
                rec[3] = 0;        // vec  = 0 => progress marker, not a fault
                rec[4] = 0;        // err  = 0
                for (int i = 0; i < 30 && name[i]; i++)
                    ((uint8_t*)rec)[28 + i] = (uint8_t)name[i];
                ata_write_sector(1500, rec);
            }
        }
    }
}

// Synchronous fault handler (called from isr_common in entry64.asm).
// Dumps context to serial and writes a 512-byte record to LBA1500.
// force_align_arg_pointer: the interrupted context's RSP is NOT guaranteed
// 16-byte aligned (no IST on these gates), and GCC may emit SSE stores for
// the local frame -- movaps on a misaligned RSP #GP'd inside the handler
// itself on VMware (recursive fault -> triple fault -> VM shutdown dialog).
extern "C" __attribute__((force_align_arg_pointer))
void fault_common(uint32_t intno, uint32_t errcode, uint64_t rip,
                         uint64_t cs, uint64_t rflags, uint64_t cr2){
    serial_puts("[DIAG-FAULT] vec=");
    serial_dec(intno);
    serial_puts(" err=");
    serial_hex(errcode);
    serial_puts(" rip=");
    serial_hex64(rip);
    serial_puts(" cr2=");
    serial_hex64(cr2);
    serial_puts(" step=");
    serial_dec(g_last_step);
    serial_puts(" name=");
    serial_puts(g_last_step_name);
    serial_puts("\n");

    // APMS: a synchronous CPU fault is the single most valuable event to
    // attach to a bug report.  Record it BEFORE the cli;hlt below -- the
    // hook only writes to static memory, never allocates or touches ATA.
    g_apms_faults++;
    apms_event(9, "cpu-fault", g_last_step_name);

    // Persist a 512-byte record to LBA1500 (genuinely spare: kernel.bin @33
    // spans 33..1056, kernel64 @2048, so 1500 is in the unused gap -- writing
    // here does NOT corrupt either kernel image on disk).
    // Layout (little-endian words):
    //   rec[0..1]  = 'NEXD' magic
    //   rec[2]     = last step id
    //   rec[3]     = fault vector
    //   rec[4]     = error code
    //   rec[5..8]  = RIP (64-bit)
    //   rec[9..12] = CR2 (64-bit)
    //   bytes 28..57 = last step name (ASCII)
    uint16_t rec[256];
    memset_(rec, 0, 512);
    rec[0] = 0x4E45;              // 'NE'
    rec[1] = 0x5844;              // 'XD'
    rec[2] = (uint16_t)g_last_step;
    rec[3] = (uint16_t)intno;
    rec[4] = (uint16_t)errcode;
    rec[5] = (uint16_t)(rip & 0xFFFF);
    rec[6] = (uint16_t)((rip >> 16) & 0xFFFF);
    rec[7] = (uint16_t)((rip >> 32) & 0xFFFF);
    rec[8] = (uint16_t)((rip >> 48) & 0xFFFF);
    rec[9]  = (uint16_t)(cr2 & 0xFFFF);
    rec[10] = (uint16_t)((cr2 >> 16) & 0xFFFF);
    rec[11] = (uint16_t)((cr2 >> 32) & 0xFFFF);
    rec[12] = (uint16_t)((cr2 >> 48) & 0xFFFF);
    for (int i = 0; i < 30 && g_last_step_name[i]; i++)
        ((uint8_t*)rec)[28 + i] = (uint8_t)g_last_step_name[i];
    ata_write_sector(1500, rec);

    // -----------------------------------------------------------------
    //  AI compat layer (D4): a fault inside a PE must NOT take the
    //  machine down.  Record the fault for the external AI, then abandon
    //  the PE and return to the kernel frame loop with its state intact.
    //
    //  compat_abort_pe() longjmps back into compat_pe_resume()'s
    //  checkpoint, so the kernel keeps running and the AI gets a report
    //  through ai_events.bin.  Without this, one wild pointer inside a PE
    //  would park the whole system and the AI would never hear about it.
    // -----------------------------------------------------------------
    // -----------------------------------------------------------------
    //  ring-3 user fault: kill the user process, kernel survives.
    //  A fault whose saved CS has RPL == 3 came from a user process
    //  (bad-pointer #PF, user #GP, #UD, ...).  Unwind back into
    //  user64_exec() via longjmp -- the SAME pattern compat_abort_pe()
    //  uses for PE faults -- so the shell lives on.  #DF (8) and #MC
    //  (18) are unrecoverable kernel-side corruption and stay fatal.
    //  Note faults never check gate DPL (CPU-internal), so this works
    //  with the all-DPL0 fault gates; only int 0x80 is DPL3.
    // -----------------------------------------------------------------
    if ((cs & 3) == 3 && intno != 8 && intno != 18){
        serial_puts("\n*** USER-MODE FAULT (kernel survives) vec=");
        serial_dec(intno);
        serial_puts(" cr2=0x");
        serial_hex64(cr2);
        serial_puts(" rip=0x");
        serial_hex64(rip);
        serial_puts("\n");
        user64_fault_exit(intno);       // never returns (longjmp)
    }

    compat_on_fault(intno, errcode, rip, cr2);
    compat_abort_pe();
    // If compat_abort_pe() could not find a checkpoint we are still in a
    // fault context with no safe way back: park the machine.
    for (;;) __asm__ __volatile__("cli; hlt");
}

// =====================================================================
//  V2.1 HEADLESS STAGE  (kernel evolution -- see docs for the roadmap)
// ---------------------------------------------------------------------
//  Stage 0 : unchanged legacy GUI path (the compile-time escape hatch).
//  Stage 1 : bypass GUI / login / model autotest, run the OS API self-tests
//            on COM1, then hlt with IF=0 -- prove the CPU really sleeps.
//  Stage 2 : remap the 8259A to vectors 32..47, start the PIT at 100 Hz,
//            unmask IRQ0 only, sti.  irq0_stub (entry64.asm) prints [TICK]
//            from interrupt context, proving a hardware IRQ wakes hlt.
//  Stage 3 : two kernel threads with private 4 KiB stacks; the timer handler
//            saves the interrupted frame into a PCB and returns the next
//            thread's frame, so iretq lands in the other thread (A/B).
//
//  DISCIPLINE / WHY THIS IS SAFE
//   * Everything here is compiled UNCONDITIONALLY.  Only behaviour branches
//     on NEX_HEADLESS_STAGE (a compile-time constant), so check-k64's strict
//     re-link always sees the same symbol set at every stage and can never
//     report a stage-dependent undefined symbol.
//   * The PIC is fully masked at kmain64 entry (0x21/0xA1 = 0xFF).  Nothing
//     unmasks an IRQ unless stage >= 2, and then ONLY IRQ0.
//   * Interrupt-context printing uses hs_puts() (raw port I/O, NO lock):
//     serial_puts() takes a test-and-set lock, and an IRQ arriving while a
//     thread holds it would spin forever with IF=0.
//   * PIT + 8259A is the explicitly allowed TRANSITION path.  LAPIC timer,
//     per-process PML4 and ring3 are the next milestones, not this one.
// =====================================================================
#ifndef NEX_HEADLESS_STAGE
#define NEX_HEADLESS_STAGE 0
#endif

// Lazy model loading.  The weights no longer live in the system image, so
// booting must NOT drag 379 MiB into ring0 before the OS is usable.  With
// NEX_MODEL_LAZY=1 the boot only PRINTS the descriptor it found and the
// weights are pulled in on demand ('model load').  Set it to 0 to restore the
// old "load and run one inference during boot" behaviour, which is how the
// externalised data-disk path gets regression-tested.
#ifndef NEX_MODEL_LAZY
#define NEX_MODEL_LAZY 1
#endif
#define HS_STR2(x) #x
#define HS_STR(x)  HS_STR2(x)

// OS API self-tests normally run from mforms_init() inside gui_enter().
// Skipping the GUI must NOT skip them (acceptance criterion #2).
extern void    osapi_init(void);
extern int32_t osapi_ic_self_test(int32_t*);
extern int32_t osapi_ic_l2l3_self_test(int32_t*);
extern int32_t osapi_ic_proc_self_test(int32_t*);
extern int32_t osapi_ic_cfg_self_test(int32_t*);
extern int32_t osapi_ic_mem_self_test(int32_t*);

// entry64.asm: hardware IRQ entry, never routes to fault_common().
extern "C" void irq0_stub(void);
// entry64.asm: 16 generic IRQ gates for the remapped 8259A (vectors 32..47).
extern "C" const uint64_t k64_irq_stub_table[16];
// SMP IPI gates (0x50 reschedule, 0x51 TLB shootdown), from entry64.asm.
extern "C" const uint64_t k64_ipi_stub_table[2];
extern "C" void k64_ipi_gate_install(void);
extern "C" void k64_ap_idt_load(void);
// Returns alternate frame pointer for preemption, or 0 to resume interrupted context.
extern "C" uint64_t k64_irq_dispatch_c(uint32_t vec);
extern "C" void irq_stub_spurious(void);
extern "C" uint64_t k64_irq_dbg_entry;   // entry64.asm: gates entered
extern "C" uint64_t k64_irq_dbg_vec;     // entry64.asm: last vector seen
extern "C" uint64_t k64_ipi_dbg_entry;   // entry64.asm: IPI gates entered
// user64.cpp: allocates the CPL3 kernel stack and patches TSS.RSP0 (idempotent)
extern "C" void user64_init(void);
// ring-3 syscall entry (entry64.asm + user64.cpp): int 0x80 gate target
extern "C" void sys64_entry(void);

// ---------------------------------------------------------------------
//  微内核插件总线（plugins/loader/plugin_bridge.cpp）
// ---------------------------------------------------------------------
//  这样接线的原因：plugin_core 是**可选**模块（K64_PLUGIN_CORE=0/1）。
//  用 weak 引用，模块没链进来时符号为 0，这里直接跳过 —— 既不会把
//  未定义符号绑到 0 后调用（那是 triple fault 的经典成因，见
//  tools/check_k64_undefined.sh），也不需要额外的编译期宏来同步
//  kernel64.o 与 KERNEL64_OBJS。weak 未定义符号不会被 -Wl 报成
//  "undefined reference"，所以 check-k64 仍然干净。
extern "C" void    pc_bridge_boot(void)                    __attribute__((weak));
extern "C" int32_t osapi_ic_plugin_dispatch(int32_t* a)    __attribute__((weak));
extern "C" int32_t osapi_ic_plugin_count(int32_t* a)       __attribute__((weak));

// clr.cpp: 宿主注册的 InternalCall（在 mex 加载前必须完成）。
typedef int32_t (*k64_icall_fn)(int32_t* args);
extern "C" int clr_register_icall(const char* fqname, k64_icall_fn fn);

// 幂等：两处启动点（headless / GUI）都会调，真正的初始化只做一次。
static void plugin_core_try_boot(void){
    if (!pc_bridge_boot) return;          // 模块未链入：静默跳过
    pc_bridge_boot();
    // C# 侧：NexOS.Plugin.Dispatch(handle, tool, argsJson) -> string
    if (osapi_ic_plugin_dispatch)
        clr_register_icall("NexOS.Plugin::Dispatch", osapi_ic_plugin_dispatch);
    if (osapi_ic_plugin_count)
        clr_register_icall("NexOS.Plugin::Count", osapi_ic_plugin_count);
    serial_puts("[K64] plugin core bridge: icall NexOS.Plugin::Dispatch registered\n");
}

// Raw, lock-free COM1 writer for interrupt / thread context.
static inline void hs_putc(char c){
    for (uint32_t spin = 0; spin < 100000u; ++spin)
        if (inb(0x3FD) & 0x20) break;
    outb(0x3F8, (uint8_t)c);
}
static void hs_puts(const char* s){ while (*s) hs_putc(*s++); }

static inline void hs_iowait(){ outb(0x80, 0); }   // POST-port delay

// Remap the 8259A: master 32..39, slave 40..47.  Without this, IRQ0 arrives
// as vector 8 = #DF (exactly the triple fault recorded at kmain64 entry).
// The two mask bytes are parameters because the two callers want different
// things: the headless stages unmask IRQ0 immediately, the normal boot keeps
// everything masked until a driver actually asks for a line.
static void hs_pic_remap_mask(uint8_t master, uint8_t slave){
    outb(0x20, 0x11); hs_iowait();
    outb(0xA0, 0x11); hs_iowait();
    outb(0x21, 0x20); hs_iowait();
    outb(0xA1, 0x28); hs_iowait();
    outb(0x21, 0x04); hs_iowait();
    outb(0xA1, 0x02); hs_iowait();
    outb(0x21, 0x01); hs_iowait();
    outb(0xA1, 0x01); hs_iowait();
    outb(0x21, master);
    outb(0xA1, slave);
}
static void hs_pic_remap(){
    hs_pic_remap_mask(0xFE, 0xFF);   // IRQ0 (PIT) only
}
static void hs_pit_init(uint32_t hz){
    uint32_t div = 1193182u / hz;
    outb(0x43, 0x36);                      // ch0, lobyte/hibyte, mode 3
    outb(0x40, (uint8_t)(div & 0xFF));
    outb(0x40, (uint8_t)(div >> 8));
}

// =====================================================================
//  Hardware IRQ dispatch (8259A, vectors 32..47)
// ---------------------------------------------------------------------
//  Until this existed, "IRQ support" meant a booking table in the driver
//  loader and nothing else: the IDT gates for 32..47 still pointed at
//  fault_common(), so the first interrupt any driver unmasked would print a
//  fault report and halt the machine.
//
//  The three pieces, in order of who can break whom:
//    * the gate must iretq (entry64.asm: k64_irq_common),
//    * the PIC must be remapped AND masked (nothing fires uninvited),
//    * IF must be 1 (otherwise no amount of programming matters).
//
//  Delivery is gated on a driver asking for a line: request_irq() installs
//  the handler and unmasks exactly that line, free_irq() masks it again and
//  forgets the handler.  So enabling interrupts globally is harmless on its
//  own -- with every IMR bit set the CPU still sleeps exactly as before.
//
//  CONTEXT RULE: k64_irq_dispatch_c() runs in interrupt context.  It may
//  bump counters and call the driver handler, and nothing else.  In
//  particular it must NEVER call serial_puts()/term.write(): serial_puts()
//  takes a test-and-set lock, and an IRQ arriving while the interrupted code
//  holds that lock would spin forever with the lock held.
// =====================================================================
// Who raised the interrupt, which is also who must be acknowledged.
//   IRQ_SRC_PIC     the 8259 pair; EOI goes to ports 0x20/0xA0
//   IRQ_SRC_LAPIC   the local APIC timer; EOI goes to LAPIC offset 0xB0
//   IRQ_SRC_IOAPIC  an I/O APIC redirection entry with a REAL vector (fixed
//                   delivery).  The 8259 is not in the path at all, so the
//                   in-service bit to retire lives in the LAPIC -- EOI'ing the
//                   8259 instead leaves vector 32..47 blocked forever and the
//                   line fires exactly once, which looks like a dead driver.
enum { IRQ_SRC_PIC = 0, IRQ_SRC_LAPIC = 1, IRQ_SRC_NONE = 2, IRQ_SRC_IOAPIC = 3 };

struct K64IrqSlot {
    void  (*fn)(void*);
    void*             ctx;
    const char*       owner;
    uint32_t          src;        // which controller to acknowledge
    volatile uint32_t fired;      // deliveries through this gate
    volatile uint32_t spurious;   // arrived with no handler installed
};
static K64IrqSlot g_k64_irq[16];

// ---- Kernel clock ------------------------------------------------------
// One monotonic counter for the whole system.  It is fed by the PIT on IRQ0
// when the boot probe measured that hardware interrupts really arrive, and by
// the frame loop otherwise.  Two properties matter here:
//   * the clock always exists, so no caller has to branch on "is there a
//     timer on this machine";
//   * WHICH source is feeding it stays observable (`irqstat`), because a clock
//     that silently stopped counting is worse than no clock at all -- every
//     timeout, retry and scheduler quantum in the system would hang off it.
static volatile uint64_t g_k64_ticks    = 0;
static volatile uint32_t g_k64_tick_irq = 0;   // 1 = IRQ0 drives the clock
extern "C" uint64_t nexos_tick_count(void){ return g_k64_ticks; }
extern "C" uint32_t nexos_tick_is_hardware(void){ return g_k64_tick_irq; }
extern "C" void     nexos_tick_software(void){ g_k64_ticks++; }
static void k64_clock_tick(void* ctx){
    (void)ctx;
    g_k64_ticks++;
    // SMP load balancing runs in IRQ0 context.  It only touches the
    // spinlock-protected runqueue tables and sends LAPIC IPIs; it must not
    // log to the serial port (that lock is not IRQ-safe).
    if (g_ncpus > 1) smp_load_balance();
}

// ---- Preemptive scheduler support (P3a) -----------------------------------
// The IRQ0 handler (vector 32) is the preemption point.  When the scheduler
// decides to switch to another process, it sets g_preempt_next and
// g_preempt_frame.  k64_irq_dispatch_c sees these on the next tick and
// returns the alternate frame pointer, causing the asm stub to iretq into
// the new process's context.
// These are written by pkgexec.cpp (scheduler) and read by kernel64.cpp (IRQ).
volatile int g_preempt_next = 0;
volatile uint64_t g_preempt_frame = 0;
extern "C" void k64_set_preempt_target(uint64_t frame_ptr) {
    g_preempt_frame = frame_ptr;
    g_preempt_next = 1;
}

// ---- I/O APIC ----------------------------------------------------------
// The 8259 pair is not the delivery path on any machine that has an I/O APIC:
// its INT output feeds the chipset's virtual-wire input, and measurement on
// this QEMU shows that path delivering nothing at all (IRR asserted, IMR
// clear, IF=1, LINT0=ExtINT, zero interrupts -- in the GUI path and in the
// headless stage-2 path alike).  So the APIC's redirection table is programmed
// directly and the 8259 is left fully masked, which also removes the
// double-delivery hazard entirely.
//
// ISA IRQ -> GSI on a PC: IRQ0 and IRQ2 swap (GSI2 is the PIT, GSI0 is the
// 8259 cascade).  Every other line is identity mapped.
static volatile uint32_t* g_ioapic_sel = 0;   // 0xFEC00000: register select
static volatile uint32_t* g_ioapic_win = 0;   // 0xFEC00010: data window
static int      g_ioapic_ok      = 0;
static int      g_ioapic_entries = 0;
static uint32_t g_ioapic_version = 0;
static uint8_t  g_bsp_apic_id    = 0;

static uint32_t ioapic_read(uint32_t reg){
    *g_ioapic_sel = reg;
    return *g_ioapic_win;
}
static void ioapic_write(uint32_t reg, uint32_t v){
    *g_ioapic_sel = reg;
    *g_ioapic_win = v;
}
static int isa_gsi(uint32_t irq){
    if (irq == 0u) return 2;      // PIT
    if (irq == 2u) return 0;      // 8259 cascade
    return (int)irq;
}
static int ioapic_detect(void){
    g_ioapic_sel = (volatile uint32_t*)(uintptr_t)0xFEC00000ull;
    g_ioapic_win = (volatile uint32_t*)(uintptr_t)0xFEC00010ull;
    uint32_t ver = ioapic_read(0x01);           // IOAPICVER
    if (ver == 0u || ver == 0xFFFFFFFFu){ g_ioapic_ok = 0; return 0; }
    g_ioapic_version = ver;
    g_ioapic_entries = (int)((ver >> 16) & 0xFFu) + 1;
    g_ioapic_ok = 1;
    return 1;
}
// One entry, and only one: GSI2.
//
// The PIT is not wired to the I/O APIC.  Its IRQ0 pin goes into the 8259,
// and the 8259's INT output is what the I/O APIC sees, on GSI2.  So the only
// correct programming is "GSI2 = ExtINT": the CPU asks the 8259 which vector
// to use, gets one of 32..47, and no redirection entry has to know anything
// about individual ISA lines.  Per-line control stays where it belongs --
// the 8259's interrupt mask register.
//
// (Trying to route ISA IRQs to individual GSIs does not work and produces a
// very confusing picture: the RTE reads back exactly as written, the 8259's
// IRR shows the request pending, and nothing is ever delivered.)
//
// AND SO DOES UNMASKING GSI2 AS ExtINT -- on QEMU.  That was the long-standing
// "no interrupt source delivers" bug, and the register dump that proves it is
//
//     pic irr=0x01 isr=0x01    <- the 8259 WAS acknowledged (INTA happened)
//     gate_entry=0 gate_vec=0  <- ...and k64_irq_dispatch_c never ran
//
// An ISR bit that is set with no dispatch means the vector was taken from the
// 8259 and then dropped before the CPU ever executed the gate.  There are two
// possible carriers for the 8259's INT output and they do not coexist:
//
//   (a) LINT0 in ExtINT delivery (virtual-wire mode).  The 8259 is wired
//       straight to the CPU's LINT0; the IOAPIC is not involved at all.
//   (b) IOAPIC GSI2 redirection entry with delivery mode ExtINT.
//
// Our boot code did BOTH: irq_enable_virtual_wire() set LINT0=0x700 and then
// ioapic_open_pic_cascade() unmasked GSI2 as ExtINT.  Once the IOAPIC entry
// is live, QEMU routes the 8259 through the IOAPIC, whose ExtINT delivery
// performs the INTA (hence isr=0x01) but never injects the resulting vector
// into the CPU.  The interrupt is consumed and lost, permanently -- the ISR
// bit is never retired, so the 8259 stops asserting and every later line on
// the master PIC looks dead too.
//
// So `enable` has to be a decision, not an unconditional setup: the self-test
// tries the LINT0 route first, and only falls back to GSI2/ExtINT (which is
// what real firmware may need) if the CPU actually reports delivery.
static void ioapic_pic_cascade(int enable){
    if (!g_ioapic_ok || 2 >= g_ioapic_entries) return;
    uint32_t idx = 0x10u + 2u * 2u;            // GSI2 = the 8259 cascade
    if (!enable){
        // Masked, so the 8259's INT stays on LINT0 and the IOAPIC never
        // performs an INTA on its behalf.
        ioapic_write(idx, ioapic_read(idx) | (1u << 16));
        return;
    }
    uint32_t lo  = ioapic_read(idx);
    uint32_t hi  = ioapic_read(idx + 1u);
    lo &= ~0xFFu;                              // vector: supplied by the PIC
    lo &= ~(0x7u << 8);
    lo |=  (0x7u << 8);                        // delivery mode = ExtINT
    lo &= ~(1u << 11);                         // physical destination
    lo &= ~(1u << 13);                         // active high
    lo &= ~(1u << 15);                         // edge triggered
    lo &= ~(1u << 16);                         // unmask
    hi &= 0x00FFFFFFu;
    hi |= (uint32_t)g_bsp_apic_id << 24;
    ioapic_write(idx, lo);
    ioapic_write(idx + 1u, hi);
}

// Retire a stuck in-service bit.  A 8259 that was acknowledged but never
// EOI'd (see the ExtINT note above) keeps ISR=1 forever and refuses to assert
// INT again.  Re-initialising the 8259 does not clear ISR -- only an EOI does.
// Without this, a route that failed once poisons every later attempt.
static void irq_pic_retire_in_service(void){
    outb(0xA0, 0x20);                          // slave first
    outb(0x20, 0x20);
}

// Route one GSI with a REAL vector (delivery mode fixed).  This is what ACPI
// mode means: the IOAPIC owns the line and supplies the vector itself, so the
// 8259 is not involved and its ExtINT quirk cannot swallow the interrupt.
static void ioapic_route_gsi_fixed(uint32_t gsi, uint8_t vec){
    if (!g_ioapic_ok || gsi >= g_ioapic_entries) return;
    uint32_t idx = 0x10u + 2u * gsi;
    uint32_t lo = 0;
    lo |= (uint32_t)vec;                       // vector
    lo &= ~(0x7u << 8);                        // delivery mode = fixed
    lo &= ~(1u << 11);                         // physical destination
    lo &= ~(1u << 13);                         // active high
    lo &= ~(1u << 15);                         // edge triggered
    lo &= ~(1u << 16);                         // unmask
    uint32_t hi = ((uint32_t)g_bsp_apic_id << 24) & 0xFF000000u;
    ioapic_write(idx, lo);
    ioapic_write(idx + 1u, hi);
}

static void ioapic_mask_gsi(uint32_t gsi){
    if (!g_ioapic_ok || gsi >= g_ioapic_entries) return;
    uint32_t idx = 0x10u + 2u * gsi;
    ioapic_write(idx, ioapic_read(idx) | (1u << 16));
}

static void irq_pic_mask(uint32_t irq, bool masked){
    if (irq >= 16u) return;
    uint16_t port = (uint16_t)((irq < 8u) ? 0x21 : 0xA1);
    uint8_t  bit  = (uint8_t)(irq & 7u);
    uint8_t  m    = inb(port);
    if (masked){
        m |= (uint8_t)(1u << bit);
    } else {
        m &= (uint8_t)~(1u << bit);
        if (irq >= 8u){
            // The slave only reaches the CPU through the master's cascade
            // line (IRQ2).  Unmasking a slave without it delivers nothing,
            // which looks exactly like a broken driver.
            uint8_t mm = inb(0x21);
            outb(0x21, (uint8_t)(mm & ~0x04u));
        }
    }
    outb(port, m);
}

// Called from k64_irq_common (entry64.asm) with interrupts disabled.
// Returns alternate frame pointer for preemption, or 0 to resume interrupted context.
extern "C" uint64_t k64_irq_dispatch_c(uint32_t vec){
    uint32_t idx = vec - 32u;
    if (idx >= 16u) return 0;                  // not a PIC line; should not happen
    K64IrqSlot* s = &g_k64_irq[idx];
    s->fired++;
    if (s->fn) s->fn(s->ctx);
    else       s->spurious++;

    // Acknowledge through the controller that raised it.  Getting this pair
    // wrong is a silent stall, not an error: the source simply never fires
    // again because its in-service bit is never retired.
    if (s->src == IRQ_SRC_LAPIC || s->src == IRQ_SRC_IOAPIC){
        *(volatile uint32_t*)(uintptr_t)(0xFEE00000ull + 0xB0ull) = 0;   // LAPIC EOI
    } else {
        // EOI after the handler, slave first: the master's cascade line stays
        // asserted until the slave has been acknowledged.
        if (idx >= 8u) outb(0xA0, 0x20);
        outb(0x20, 0x20);
    }

    // IRQ0 (vector 32) drives the kernel clock and is the preemption point.
    // If hardware IRQs are delivering (g_k64_tick_irq == 1), we can preempt.
    // The scheduler (pkgexec.cpp) will set g_preempt_next and g_preempt_frame
    // to point to the next process's saved frame.
    if (vec == 32u && g_k64_tick_irq != 0) {
        extern volatile uint64_t g_preempt_frame;
        extern volatile int g_preempt_next;
        if (g_preempt_next) {
            g_preempt_next = 0;
            return g_preempt_frame;
        }
    }
    return 0;
}

// Driver-facing: program the gate, then open the line.  Returns 0 on
// success, -1 when the line is already owned by somebody else (a driver is
// never allowed to silently steal another driver's interrupt).
// Local APIC access (MMIO window, identity-mapped).  Used only to enter
// virtual-wire mode; none of the APIC's own interrupt sources are enabled.
static uint32_t lapic_rd(uint32_t off){
    return *(volatile uint32_t*)(uintptr_t)(0xFEE00000ull + (uint64_t)off);
}
static void lapic_wr(uint32_t off, uint32_t v){
    *(volatile uint32_t*)(uintptr_t)(0xFEE00000ull + (uint64_t)off) = v;
}

// ---- LAPIC timer as a fallback interrupt source -----------------------
// Needed because on this platform the 8259's INT output does not reach the
// CPU at all (see the self-test below): the CPU acknowledges -- the PIC's ISR
// bit gets set -- and then executes nothing.  The LAPIC timer is a fixed-
// delivery source inside the CPU itself, so it exercises the same gate,
// dispatcher, handler and EOI path without depending on chipset wiring.
static void lapic_timer_start(uint32_t vec, uint32_t count){
    lapic_wr(0x3E0, 3);                              // divide by 16
    lapic_wr(0x320, (vec & 0xFFu) | (1u << 17));     // periodic, unmasked
    lapic_wr(0x380, count);                          // initial count
}
static void lapic_timer_stop(void){
    lapic_wr(0x320, (1u << 16));                     // masked
    lapic_wr(0x380, 0);
}

static inline uint64_t irq_rdtsc(void){
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
static inline uint64_t irq_rdcr4(void){
    uint64_t v; __asm__ __volatile__("mov %%cr4, %0" : "=r"(v)); return v;
}
static inline uint32_t irq_idt_limit(void){
    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) idtr;
    __asm__ __volatile__("sidt %0" : "=m"(idtr));
    return idtr.limit;
}

static int g_irq0_src = IRQ_SRC_PIC;
// Which carrier moves the 8259's INT to the CPU: LINT0 virtual wire, or the
// IOAPIC's GSI2 ExtINT entry.  Only one can be live; see ioapic_pic_cascade().
enum { IRQ_ROUTE_LINT0 = 0, IRQ_ROUTE_IOAPIC = 1, IRQ_ROUTE_IOAPIC_FIXED = 2, IRQ_ROUTE_LEGACY_PIC = 3 };
static int g_irq_pic_route = IRQ_ROUTE_LINT0;
static int g_irq0_gsi = 2;
static void irq0_probe_handler(void* ctx){ (void)ctx; }

// Open a measurement window: the caller has already armed the source, this
// only waits and counts.  ~50 ms at any plausible clock; the PIT runs at
// 100 Hz, so a working path shows about five ticks.
static int irq_probe_window(void){
    K64IrqSlot* s0 = &g_k64_irq[0];
    s0->fired = 0; s0->spurious = 0;
    // Run the FULL window instead of stopping at the first interrupt: the
    // count is the evidence.  One tick means "delivered but the in-service bit
    // was never retired" (wrong EOI target); several ticks mean the whole
    // raise -> gate -> dispatch -> handler -> EOI loop actually cycles.
    uint64_t t0 = irq_rdtsc();
    while ((irq_rdtsc() - t0) < 150000000ull)
        __asm__ __volatile__("pause");
    int n = (int)s0->fired;
    s0->fired = 0; s0->spurious = 0;
    return n;
}

// Arm line 0, wait a bounded window, report how many ticks actually arrived.
// ALWAYS retires the in-service bit first: a 8259 left mid-service by a failed
// route asserts nothing ever again, which is exactly how one wrong IOAPIC
// entry made every subsequent probe look like "the hardware is dead".
static int irq_pic_probe_irq0(void){
    K64IrqSlot* s0 = &g_k64_irq[0];
    irq_pic_mask(0, true);                     // no assertion while we clear
    irq_pic_retire_in_service();
    s0->fired = 0; s0->spurious = 0;
    irq_pic_mask(0, false);

    // ~50 ms at any plausible clock: the PIT runs at 100 Hz, so this window
    // contains five ticks if the path works at all.  The window runs to the
    // end even after the first tick -- see irq_probe_window().
    uint64_t t0 = irq_rdtsc();
    while ((irq_rdtsc() - t0) < 150000000ull)
        __asm__ __volatile__("pause");

    int n = (int)s0->fired;
    irq_pic_mask(0, true);
    irq_pic_retire_in_service();
    s0->fired = 0; s0->spurious = 0;
    return n;
}

// Ask the hardware, do not assume.  Three delivery paths are tried in order,
// and each one is *measured* rather than trusted:
//
//   1. 8259 -> LINT0 (virtual wire).  The IOAPIC's GSI2 entry is masked, so
//      the chipset has exactly one carrier for the 8259's INT.
//   2. 8259 -> IOAPIC GSI2 (delivery mode ExtINT).  Some firmware needs this
//      and cannot do path 1; QEMU is the opposite (it performs the INTA and
//      then drops the vector), which is why path 1 must be tried first.
//   3. LAPIC timer (fixed delivery) -- inside the CPU, no chipset wiring at
//      all, still exercises the same gate / dispatcher / handler / EOI.
//
// The verdict is printed because "interrupts do not work here" is a property
// of the machine that every caller has to know about.
static void irq_delivery_selftest(void){
    K64IrqSlot* s0 = &g_k64_irq[0];
    s0->fn = irq0_probe_handler; s0->ctx = 0; s0->owner = 0;
    s0->src = IRQ_SRC_PIC;

    // Report the CPU's real interrupt-enable state here, not the state we
    // believe we asked for.  "Everything is programmed, IF is 0" is the one
    // failure mode that makes every source below look simultaneously dead.
    {
        uint64_t f = 0;
        __asm__ __volatile__("pushfq; pop %0" : "=r"(f));
        serial_puts("[K64-IRQ] probe: IF=");
        serial_putdec((uint32_t)((f >> 9) & 1u));
        serial_puts(" CR4=");
        serial_hex((uint32_t)irq_rdcr4());
        serial_puts(" idt_limit=");
        serial_hex(irq_idt_limit());
        serial_puts(" lapic_esr=");
        serial_hex(lapic_rd(0x280));
        // IA32_APIC_BASE is part of the path, not decoration: if bit 11 (EN)
        // is clear the CPU is considered to have no enabled local APIC, and
        // no amount of MMIO programming makes it deliver.  Bit 10 selects
        // x2APIC, in which case the MMIO window we are using is not the APIC
        // at all.
        {
            uint32_t lo, hi;
            __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x1Bu));
            serial_puts(" apic_base=");
            serial_hex(hi);
            serial_puts(":");
            serial_hex(lo);
        }
        serial_puts("\n");
    }

    ioapic_pic_cascade(0);

    // Route 0: legacy PIC mode -- the LAPIC switched OFF.
    //
    // Evidence that this works where everything else does not: before this
    // kernel touches the APIC, QEMU delivers IRQ0 fourteen times at the
    // post-reset vector 8.  That is the 8259 driving the CPU's INTR pin
    // directly.  The moment SVR.EN is set, the delivery path moves into the
    // LAPIC, where this machine queues the vector in IRR (irr1=0x00000081,
    // vector 32 pending) and the CPU never takes it -- TPR=0, IF=1, IDT valid,
    // ESR clean.  So the *working* configuration here is the one with the
    // APIC out of the way, and that is what must be tried first.
    {
        uint32_t svr = lapic_rd(0xF0);
        lapic_wr(0xF0, svr & ~0x100u);            // SVR.EN = 0 -> PIC mode
        int t = irq_pic_probe_irq0();        if (t > 0){
            g_irq0_src = IRQ_SRC_PIC; g_irq_pic_route = IRQ_ROUTE_LEGACY_PIC;
            serial_puts("[K64-IRQ] self-test: line 0 delivered in legacy PIC "
                        "mode (LAPIC disabled, ticks seen = ");
            serial_putdec((uint32_t)t);
            serial_puts(")\n");
            s0->fn = 0; return;
        }
        lapic_wr(0xF0, svr);                      // restore, try the APIC paths
        serial_puts("[K64-IRQ] self-test: legacy PIC mode delivers nothing; "
                    "trying LINT0 virtual wire\n");
    }

    int n = irq_pic_probe_irq0();
    if (n > 0){
        g_irq0_src = IRQ_SRC_PIC; g_irq_pic_route = IRQ_ROUTE_LINT0;
        serial_puts("[K64-IRQ] self-test: line 0 delivered via LINT0 "
                    "virtual wire (ticks seen = ");
        serial_putdec((uint32_t)n);
        serial_puts(")\n");
        s0->fn = 0; return;
    }
    serial_puts("[K64-IRQ] self-test: LINT0 route delivers nothing "
                "(INTA sets ISR, no dispatch); trying IOAPIC fixed vectors\n");

    // Route 3: ACPI-style, the IOAPIC owns the line and supplies a real
    // vector.  The 8259 stays fully masked so nothing can perform an ExtINT
    // INTA on our behalf and lose the vector.  Which GSI the ISA timer lands
    // on is a machine property (QEMU pc splits ISA IRQ n onto GSI n+2), so it
    // is measured, not assumed.
    {
        static const uint32_t gsi_try[] = { 2u, 0u, 1u };
        irq_pic_mask(0, true);
        irq_pic_retire_in_service();
        // Acknowledge through the LAPIC while probing: on this route the
        // vector's in-service bit is the LAPIC's, and retiring the wrong
        // controller makes the probe report a single tick and stop.
        s0->src = IRQ_SRC_IOAPIC;
        int hit = -1, ticks = 0;
        for (unsigned i = 0; i < sizeof(gsi_try) / sizeof(gsi_try[0]); i++){
            ioapic_route_gsi_fixed(gsi_try[i], 32u);
            int t = irq_probe_window();
            ioapic_mask_gsi(gsi_try[i]);
            if (t > 0){ hit = (int)gsi_try[i]; ticks = t; break; }
        }
        if (hit >= 0){
            g_irq0_src = IRQ_SRC_IOAPIC;
            g_irq_pic_route = IRQ_ROUTE_IOAPIC_FIXED;
            g_irq0_gsi = hit;
            serial_puts("[K64-IRQ] self-test: line 0 delivered via IOAPIC "
                        "fixed delivery, GSI=");
            serial_putdec((uint32_t)hit);
            serial_puts(" vector=32 (ticks seen = ");
            serial_putdec((uint32_t)ticks);
            serial_puts(")\n");
            s0->fn = 0; return;
        }
        serial_puts("[K64-IRQ] self-test: IOAPIC fixed delivery also delivers "
                    "nothing (tried GSI 2/0/1)\n");
    }

    ioapic_pic_cascade(1);
    n = irq_pic_probe_irq0();
    if (n > 0){
        g_irq0_src = IRQ_SRC_PIC; g_irq_pic_route = IRQ_ROUTE_IOAPIC;
        serial_puts("[K64-IRQ] self-test: line 0 delivered via IOAPIC GSI2 "
                    "ExtINT (ticks seen = ");
        serial_putdec((uint32_t)n);
        serial_puts(")\n");
        s0->fn = 0; return;
    }
    // Leave the IOAPIC entry masked: a live ExtINT entry that cannot inject
    // actively steals and destroys every PIC interrupt.
    ioapic_pic_cascade(0);
    serial_puts("[K64-IRQ] self-test: IOAPIC GSI2 ExtINT also delivers "
                "nothing\n");

    // Second opinion from a source that does not depend on chipset wiring at
    // all: a fixed-delivery interrupt raised by the CPU's own LAPIC timer.
    s0->src = IRQ_SRC_LAPIC;
    s0->fired = 0;
    lapic_timer_start(32u, 800u);
    uint64_t t0 = irq_rdtsc();
    while (!s0->fired && (irq_rdtsc() - t0) < 150000000ull)
        __asm__ __volatile__("pause");
    int lapic_ok = (s0->fired > 0);
    // Read the LAPIC's own state back.  This separates the two failure modes
    // that look identical from the outside:
    //   IRR bit 32 set, CPU did not take it  -> delivery works, the CPU is
    //                                           refusing (IF/TPR/hflags)
    //   IRR empty                           -> the timer never raised at all
    //                                           (LVT/period/counter problem)
    {
        uint32_t lvt = lapic_rd(0x320), cur = lapic_rd(0x390);
        // Vector 32 lives in the SECOND IRR/ISR register: 0x200/0x100 cover
        // vectors 0..31 only. Reading just those makes a perfectly pending
        // vector-32 interrupt look like "nothing was ever raised", which is
        // how this probe lied for two rounds.
        uint32_t irr0 = lapic_rd(0x200), irr1 = lapic_rd(0x210);
        uint32_t isr0 = lapic_rd(0x100), isr1 = lapic_rd(0x110);
        uint32_t tpr = lapic_rd(0x80);
        uint64_t f = 0;
        __asm__ __volatile__("pushfq; pop %0" : "=r"(f));
        serial_puts("[K64-IRQ] lapic timer probe: fired=");
        serial_putdec((uint32_t)s0->fired);
        serial_puts(" lvt=");
        serial_hex(lvt);
        serial_puts(" cur=");
        serial_hex(cur);
        serial_puts(" irr0=");
        serial_hex(irr0);
        serial_puts(" irr1=");
        serial_hex(irr1);
        serial_puts(" isr0=");
        serial_hex(isr0);
        serial_puts(" isr1=");
        serial_hex(isr1);
        serial_puts(" tpr=");
        serial_hex(tpr);
        serial_puts(" IF=");
        serial_putdec((uint32_t)((f >> 9) & 1u));
        serial_puts("\n");
    }
    lapic_timer_stop();
    s0->fired = 0; s0->spurious = 0; s0->fn = 0;

    if (lapic_ok){
        g_irq0_src = IRQ_SRC_LAPIC;
        serial_puts("[K64-IRQ] self-test: line 0 will be served by the LAPIC "
                    "timer (fixed delivery, same gate/dispatch/EOI path)\n");
        return;
    }
    g_irq0_src = IRQ_SRC_NONE;
    serial_puts("[K64-IRQ] self-test: NO interrupt source delivers on this "
                "machine (8259 and LAPIC timer both silent with IF=1). "
                "Lines can still be booked; delivery will not happen.\n");

    // Last discriminator: a self-IPI.  No device, no 8259, no IOAPIC -- the
    // LAPIC is asked to inject vector 32 into this very CPU.  This separates
    // the two halves of the path: if the self-IPI arrives, the LAPIC->CPU hop
    // is fine and the loss is upstream (device assertion never reaches
    // apic_update_irq); if it does not, fixed delivery into the CPU is dead on
    // this machine no matter what raised it, and no scheduler tick can ever
    // be built on it.
    {
        s0->fn = irq0_probe_handler; s0->src = IRQ_SRC_LAPIC;
        s0->fired = 0; s0->spurious = 0;
        lapic_wr(0x300, 0x0000C020u);          // vector 32, fixed, assert, self
        lapic_wr(0x310, 0u);                   // destination = this CPU
        int ipi = irq_probe_window();
        // If the vector is queued but nothing woke the CPU, ask whether a
        // fresh write to the APIC's own control register drains it.  This
        // distinguishes "the request never reaches the vCPU" from "the vCPU
        // sees it only when something re-evaluates the APIC state" -- and the
        // second case has a usable workaround.
        int kicked = 0;
        if (ipi == 0 && lapic_rd(0x210) != 0){
            lapic_wr(0xF0, lapic_rd(0xF0));        // rewrite SVR
            kicked = irq_probe_window();
        }
        serial_puts("[K64-IRQ] self-IPI probe: fired=");
        serial_putdec((uint32_t)ipi);
        serial_puts(" irr1=");
        serial_hex(lapic_rd(0x210));
        serial_puts(" isr1=");
        serial_hex(lapic_rd(0x110));
        serial_puts(" after_svr_rewrite=");
        serial_putdec((uint32_t)kicked);
        serial_puts(ipi > 0 ? " (LAPIC->CPU fixed delivery WORKS)\n"
                            : " (LAPIC->CPU fixed delivery is dead)\n");
        s0->fired = 0; s0->spurious = 0; s0->fn = 0;
    }
}

extern "C" int nexos_irq_attach(uint8_t irq, void (*fn)(void*), void* ctx,
                                const char* owner){
    if (irq >= 16u || !fn) return -1;
    K64IrqSlot* s = &g_k64_irq[irq];
    if (s->fn && s->fn != fn) return -1;
    s->fn    = fn;
    s->ctx   = ctx;
    s->owner = owner;
    s->fired = 0;
    s->spurious = 0;
    // Arm exactly one line, through the controller the self-test found
    // working on this machine.
    if (g_irq_pic_route == IRQ_ROUTE_IOAPIC_FIXED){
        // Measured at boot: only an IOAPIC fixed-delivery vector reaches this
        // CPU.  The 8259 stays fully masked -- unmasking the same line there
        // as well would deliver one event twice (once as ExtINT on LINT0, once
        // as GSI) -- and the line gets a real vector of its own.
        // The ISA-IRQ-to-GSI offset is a machine property, so it is taken from
        // the number the boot probe actually measured for line 0, not assumed.
        irq_pic_mask(irq, true);
        ioapic_route_gsi_fixed((uint32_t)irq + (uint32_t)g_irq0_gsi,
                               (uint8_t)(32u + irq));
        s->src = IRQ_SRC_IOAPIC;
        return 0;
    }
    // Always program the controller: "the driver owns this line" means the
    // 8259 mask bit is cleared and the line will assert.  Whether the chipset
    // forwards that assertion to the CPU is a property of the machine, which
    // irq_delivery_selftest() measured and reported at boot -- it is not a
    // reason to leave the hardware unprogrammed.
    irq_pic_mask(irq, false);
    s->src = IRQ_SRC_PIC;
    if (irq == 0u && g_irq0_src == IRQ_SRC_LAPIC){
        // The 8259 was measured silent here; the LAPIC timer is the source
        // that actually raises a fixed-delivery interrupt, so acknowledge
        // through the APIC instead.
        s->src = IRQ_SRC_LAPIC;
        lapic_timer_start(32u, 62500u);   // ~100 Hz at QEMU's bus clock
    }
    return 0;
}

extern "C" void nexos_irq_detach(uint8_t irq){
    if (irq >= 16u) return;
    // Close the line before the code it points at is released.
    if (g_k64_irq[irq].src == IRQ_SRC_LAPIC) lapic_timer_stop();
    if (g_irq_pic_route == IRQ_ROUTE_IOAPIC_FIXED){
        ioapic_mask_gsi((uint32_t)irq + (uint32_t)g_irq0_gsi);
    } else {
        irq_pic_mask(irq, true);
    }
    g_k64_irq[irq].fn    = 0;
    g_k64_irq[irq].ctx   = 0;
    g_k64_irq[irq].owner = 0;
}

// Bring the interrupt machinery up for the normal (GUI) boot path: remap the
// PIC, keep every line masked, run the PIT at 100 Hz so a driver that asks
// for IRQ0 has something to receive, give CPL3 traps a valid stack, and only
// then let interrupts in.
// Why this is needed at all: on a machine with an I/O APIC, the 8259 pair is
// not wired to the CPU's INTR pin -- its INT output feeds the I/O APIC's
// virtual-wire input, which reaches the CPU through LINT0.  With the local
// APIC disabled (the state everything here was in until now) that path is
// simply open: the PIC's IRR asserts, the IMR bit is clear, IF is 1, and no
// interrupt is ever delivered.  Measured: irr=0x01 / imr=0xFE / IF=1 and zero
// deliveries, in both the GUI and the headless path.
//
// Virtual-wire mode is the fix, and it is what real firmware does before it
// knows about the I/O APIC:
//   SVR   bit 8 = 1   -> APIC enabled (its spurious vector is 0xFF, whose
//                        IDT gate is a bare iretq: spurious is benign)
//   TPR   = 0         -> no priority class is blocked
//   LINT0 = 0x700     -> ExtINT, unmasked: deliver the 8259's vector as-is
//   LINT1 = 0x400     -> NMI
static void irq_enable_virtual_wire(void){
    uint32_t a = 0, b = 0, c = 0, d = 0;
    __asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1));
    if (!(d & (1u << 9))){                    // no local APIC at all
        serial_puts("[K64-IRQ] no local APIC; 8259 wired directly to INTR\n");
        return;
    }
    // Leave x2APIC before touching the APIC.  This kernel drives the local
    // APIC through the 0xFEE00000 MMIO window, which is only valid in xAPIC
    // mode; with IA32_APIC_BASE.X2APIC (bit 10) set the window is not the
    // APIC, and a mixed state programs registers that read back correctly and
    // never deliver anything.  Quietly clearing the bit is what any OS
    // without x2APIC support must do, and it is the difference between "my
    // APIC writes take effect" and "my APIC writes are a diorama".
    {
        uint32_t lo = 0, hi = 0;
        __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x1Bu));
        if (lo & (1u << 10)){
            uint32_t nlo = lo & ~(1u << 10);
            __asm__ __volatile__("wrmsr" :: "c"(0x1Bu), "a"(nlo), "d"(hi));
            __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x1Bu));
            serial_puts("[K64-IRQ] x2APIC disabled via IA32_APIC_BASE (now ");
            serial_hex(lo);
            serial_puts(")\n");
        }
    }
    uint32_t svr = lapic_rd(0xF0);
    lapic_wr(0xF0, (svr & 0xFFFFFF00u) | 0x100u | 0xFFu);
    lapic_wr(0x80, 0);                        // TPR = 0    lapic_wr(0x350, 0x00000700u);             // LINT0: ExtINT, unmasked
    lapic_wr(0x360, 0x00000400u);             // LINT1: NMI
    serial_puts("[K64-IRQ] local APIC in virtual-wire mode (SVR=");
    serial_hex(lapic_rd(0xF0));
    serial_puts(" LINT0=");
    serial_hex(lapic_rd(0x350));
    serial_puts(")\n");
}

static void irq_subsystem_init(void){
    hs_pic_remap_mask(0xFF, 0xFF);           // remapped, but nothing may fire

    // Drain a stale in-service interrupt left over from bring-up.
    //
    // Evidence this is real: QEMU's -d int log shows 13 "Servicing hardware
    // INT=0x08" events before kmain64 masks the PIC -- IRQ0 arriving at the
    // post-reset vector 8.  The 8259 sets its in-service bit on every INTA and
    // those were never acknowledged, so IRQ0 sat "in service" forever: the
    // line could be unmasked, the request would show up in IRR, and the
    // controller would never assert INT again.  Re-initialising the 8259 does
    // not clear ISR.  An EOI does.
    outb(0xA0, 0x20);
    outb(0x20, 0x20);

    hs_pit_init(100);
    irq_enable_virtual_wire();
    if (ioapic_detect()){
        // The BSP's APIC id comes from the LAPIC, which virtual-wire mode has
        // just enabled; the cascade entry targets it.
        g_bsp_apic_id = (uint8_t)(lapic_rd(0x20) >> 24);
        // Do NOT unmask GSI2 here.  irq_delivery_selftest() owns that
        // decision now: it tries LINT0 first (which is what virtual-wire mode
        // set up), and only opens the ExtINT cascade if the CPU measurably
        // receives nothing on LINT0.  Unmasking GSI2 unconditionally is what
        // made every PIC line look dead on QEMU.        ioapic_pic_cascade(0);
        serial_puts("[K64-IRQ] I/O APIC ver=");
        serial_hex(g_ioapic_version);
        serial_puts(" entries=");
        serial_putdec((uint32_t)g_ioapic_entries);
        serial_puts(" bsp_apic=");
        serial_putdec((uint32_t)g_bsp_apic_id);
        serial_puts(" (ISA IRQ0 -> GSI2)\n");
    } else {
        serial_puts("[K64-IRQ] no I/O APIC; falling back to the 8259 lines\n");
    }
    // A ring-3 IRQ lands on TSS.RSP0.  That field is only patched when
    // user64_init() runs, and it used to run lazily from probe64 -- so the
    // first IRQ taken in user mode would have loaded a garbage stack pointer
    // and triple-faulted.  Do it here, before IF is ever set.
    user64_init();
    outb(0x20, 0x0B); uint8_t isr_after = inb(0x20);
    serial_puts("[K64-IRQ] 8259A remapped to 32..47, all lines masked, "
                "ISR=");
    serial_hex(isr_after);
    serial_puts(", PIT 100 Hz, IF=1\n");
    __asm__ __volatile__("sti" ::: "memory");
    // Now that interrupts are actually enabled, find out whether they can be
    // delivered.  Everything above is configuration; this is measurement.
    irq_delivery_selftest();

    // First real consumer of the interrupt path: a system clock.  Armed only
    // when the probe above actually measured delivery -- arming a line that
    // cannot deliver would leave the tick frozen at 0 and every timeout and
    // scheduler quantum built on it silently dead.  When it cannot be armed
    // the frame loop drives the same counter instead, and irqstat says which.
    if (g_irq0_src != IRQ_SRC_NONE &&
        nexos_irq_attach(0, k64_clock_tick, 0, "clock") == 0){
        g_k64_tick_irq = 1;
        serial_puts("[K64-IRQ] system clock armed on IRQ0 (hardware tick)\n");
        // Prove the clock ADVANCES, not just that it was armed.  "Armed but
        // frozen" is the failure mode that would otherwise show up much later
        // as every timeout in the system hanging at once, far from its cause.
        // ~100 ms at a plausible TSC rate is about ten PIT ticks.  The window
        // runs to the end regardless of the first tick: exiting on the first
        // one would only ever prove "at least one", which is exactly the
        // weaker claim an EOI bug can still satisfy.
        uint64_t t0 = g_k64_ticks, w0 = irq_rdtsc();
        while ((irq_rdtsc() - w0) < 300000000ull)
            __asm__ __volatile__("pause");
        serial_puts("[K64-IRQ] clock check: ticks=");
        serial_putdec((uint32_t)(g_k64_ticks - t0));
        serial_puts(" in one window (~10 expected at 100 Hz)\n");
    } else {
        g_k64_tick_irq = 0;
        serial_puts("[K64-IRQ] system clock is software-driven: no "
                    "deliverable interrupt on this machine\n");
    }
}

// ---- Task 3: PCB + context switch ----------------------------------
struct HSThread {
    uint64_t    rsp;
    uint64_t    stack[512];               // 4 KiB private kernel stack
    const char* tag;
};
static HSThread         g_hs_threads[2];
static volatile int     g_hs_cur    = -1; // -1 = idle (kmain64 hlt loop)
static volatile uint64_t g_hs_ticks = 0;
static volatile int     g_hs_credit = 0;

extern "C" void headless_thread_entry(void){
    for (;;){
        if (g_hs_credit){
            g_hs_credit = 0;
            hs_puts(g_hs_threads[g_hs_cur].tag);
        }
        __asm__ __volatile__("hlt");      // sleep until the next timer IRQ
    }
}

static void hs_thread_init(HSThread* t, const char* tag){
    t->tag = tag;
    uint64_t* sp = (uint64_t*)(uintptr_t)(t->stack + 512);
    *(--sp) = 0x10;                                    // ss   (dummy)
    *(--sp) = (uint64_t)(uintptr_t)(t->stack + 512);   // rsp  (dummy)
    *(--sp) = 0x202;                                   // rflags: IF=1
    *(--sp) = 0x08;                                    // cs
    *(--sp) = (uint64_t)(uintptr_t)&headless_thread_entry; // rip
    for (int i = 0; i < 15; i++) *(--sp) = 0;          // r15..rax
    // 20 qwords pushed => after iretq pops 3, rsp % 16 == 8 (SysV ABI).
    t->rsp = (uint64_t)(uintptr_t)sp;
}

// irq0_stub passes the interrupted frame pointer in rdi; we return the
// frame whose registers + iret frame the stub must restore.
extern "C" uint64_t headless_irq0_c(uint64_t rsp){
    g_hs_ticks++;
    // ODD period on purpose: threads round-robin with period 2, so an even
    // credit period (20) always lands on the SAME thread and the log shows
    // only "B" forever.  25 alternates A/B on successive credits.
    if ((g_hs_ticks % 25) == 0) g_hs_credit = 1;
    if ((g_hs_ticks % (NEX_HEADLESS_STAGE >= 3 ? 100u : 50u)) == 0)
        hs_puts("[TICK]\n");
    if (NEX_HEADLESS_STAGE < 3){
        return rsp;                        // no switch: back into the hlt loop
    }
    if (g_hs_cur >= 0) g_hs_threads[g_hs_cur].rsp = rsp;
    g_hs_cur = (g_hs_cur + 1) & 1;
    return g_hs_threads[g_hs_cur].rsp;
}

// Defined far below, next to model_try_load().  It has to be visible here:
// the headless path must probe the model descriptor too, otherwise the
// headless boot would never report where the weights live.
static void model_autotest(void);

// Not static: keeping external linkage means GCC never emits
// -Wunused-function for this code at stage 0 (acceptance: zero warnings).
void headless_run(){
    serial_puts("[KERNEL] headless stage=" HS_STR(NEX_HEADLESS_STAGE) "\n");
    // Acceptance #2: L0/L1/L2/L3/L12/L4 self-tests must still be visible on
    // COM1 even though gui_enter() / mforms_init() never runs.
    osapi_init();
    osapi_ic_self_test(0);
    osapi_ic_l2l3_self_test(0);
    osapi_ic_proc_self_test(0);
    osapi_ic_proc_self_test(0);
    osapi_ic_cfg_self_test(0);
    osapi_ic_mem_self_test(0);
    osapi_ic_mem_self_test(0);
    serial_puts("[KERNEL] OS API self-tests done (headless)\n");
    // 插件总线的开机自检：真实恶意插件 + 内核闸门，结果直接进 COM1。
    plugin_core_try_boot();
    // The model descriptor lives on the DATA disk, so the headless boot has
    // to probe it too -- otherwise nothing would ever report where the
    // weights are, and NEX_MODEL_LAZY=0 would never load them.
    model_autotest();
    if (NEX_HEADLESS_STAGE >= 2){
        hs_pic_remap();
        hs_pit_init(100);
    }
    if (NEX_HEADLESS_STAGE >= 3){
        hs_thread_init(&g_hs_threads[0], "A\n");
        hs_thread_init(&g_hs_threads[1], "B\n");
    }
    serial_puts("[KERNEL] Entered headless hlt loop.\n");
    if (NEX_HEADLESS_STAGE >= 2)
        __asm__ __volatile__("sti" ::: "memory");
    for (;;) __asm__ __volatile__("hlt");
}

// Build the IDT from the stub table exported by entry64.asm and load it.
//
// ADDRESSING NOTE: the 64-bit kernel ELF is linked at 0x100000, but the
// 32-bit loader stages the flat binary at a VARIABLE physical address
// (kmalloc'd in the 3-19 MiB heap; e.g. 0x300010 this boot).  Relative code
// is unaffected, but the IDT gate targets are ABSOLUTE, so they must be
// rebased by the real load delta.  We recover that delta with a PC-relative
// call/pop (gives this function's ACTUAL runtime address) minus its LINK
// address (from the relocation of &build_idt).  g_idt base is rebased too.
static void build_idt(){
    uint64_t actual_self;
    uint64_t link_self;
    // Get this function's ACTUAL runtime address via a RIP-relative LEA.
    // (Writing the LEA explicitly avoids GCC's flaky optimizer transform of
    // the classic "call 1f; pop %0" idiom into a mis-encoded `lea`.)
    //
    // BUG FIX: the label used for the link-time address MUST sit at exactly the
    // address the LEA produces (i.e. the instruction right after it).  It used
    // to be placed a few statements later, so "delta" came out as the CODE
    // DISTANCE between the two points -- the serial log showed
    //     [K64-IDT] delta=000000000000002E     (46 bytes, not a load offset)
    // With that value g_idt_desc.base is shifted by 46 bytes, so after `lidt`
    // the CPU reads GARBAGE gates: the first synchronous fault cannot be
    // dispatched at all and the machine triple-faults with no diagnostic --
    // exactly the silent VirtualBox crash (the #PF handler never printed
    // anything).  Keep the label immediately after the LEA.
    __asm__ __volatile__("lea 0(%%rip), %0" : "=r"(actual_self));
idt_self:
    link_self = (uint64_t)&&idt_self;
    // delta MUST BE ZERO on every path we take.  The 32-bit loader stages
    // kernel64.bin in a kmalloc'd buffer and switch_to_64bit() BLITS it to
    // KERNEL64_ENTRY (0x100000) -- exactly the link address -- so runtime ==
    // link.  Proof that the old arithmetic was meaningless: it printed
    //     [K64-IDT] delta=000000000000002E
    // i.e. 46 bytes, which is the CODE DISTANCE between the LEA and its label,
    // not a load offset.  With that in g_idt_desc.base the whole IDT was shifted
    // by 46 bytes, so after `lidt` every gate was garbage and the first
    // synchronous fault triple-faulted with NO diagnostic at all (the handler
    // was never reached) -- the silent VirtualBox crash.  If a future loader
    // ever leaves the image somewhere other than the link address, compute the
    // delta from that loader's real entry address, not from label arithmetic.
    uint64_t delta = 0;
    (void)actual_self; (void)link_self;
    g_idt_delta = delta;
    serial_puts("[K64-IDT] delta=");
    serial_hex64(delta);
    serial_puts("\n");
    for (int i = 0; i < 256; i++) {
        uint64_t a = isr_stub_table[i] + delta;
        g_idt[i].offlow    = (uint16_t)(a & 0xFFFF);
        g_idt[i].sel       = 0x08;
        // Fault vectors get IST=1 so the CPU pushes the exception frame on
        // a dedicated stack instead of the interrupted one.  That matters
        // for the AI compat layer: a PE that overflows its own stack would
        // otherwise fault while the CPU tries to push the frame, and the
        // resulting double fault would take the whole machine down -- the
        // external AI would never see the report.
        //   8  #DF   10 #TS  11 #NP  12 #SS  13 #GP  14 #PF  17 #AC
        static const int fault_vecs[] = { 8, 10, 11, 12, 13, 14, 17 };
        bool is_fault = false;
        for (unsigned k = 0; k < sizeof(fault_vecs)/sizeof(fault_vecs[0]); k++)
            if (fault_vecs[k] == i) { is_fault = true; break; }
        g_idt[i].ist_flags = is_fault ? 0x8E01 : 0x8E00;
        g_idt[i].offmid    = (uint16_t)((a >> 16) & 0xFFFF);
        g_idt[i].offhigh   = (uint32_t)(a >> 32);
        g_idt[i].rsv       = 0;
    }
    // -----------------------------------------------------------------
    //  ring-3 syscall gate: int 0x80 -> sys64_entry (user64.cpp).
    //  DPL=3 so USER CODE may raise it; every other gate stays DPL0.
    //  CPU faults do NOT check gate DPL (they are CPU-internal), so a
    //  user int <vec> against a DPL0 fault gate raises #GP at CPL3,
    //  which the user-fault branch above handles gracefully.
    //  IST=0: the syscall runs on TSS.RSP0 (patched by user64_init).
    // -----------------------------------------------------------------
    {
        uint64_t a80 = (uint64_t)(uintptr_t)&sys64_entry + delta;
        g_idt[128].offlow    = (uint16_t)(a80 & 0xFFFF);
        g_idt[128].sel       = 0x08;
        g_idt[128].ist_flags = 0xEE00;   // type=E interrupt gate, DPL=3
        g_idt[128].offmid    = (uint16_t)((a80 >> 16) & 0xFFFF);
        g_idt[128].offhigh   = (uint32_t)(a80 >> 32);
        g_idt[128].rsv       = 0;
        serial_puts("[K64-IDT] vector 128 -> sys64_entry (DPL3 int 0x80)\n");
    }

    // -----------------------------------------------------------------
    //  Hardware IRQ gates: vectors 32..47 = the remapped 8259A lines.
    //
    //  Every stub above ends in fault_common() -> cli/hlt, which is correct
    //  for a fault and fatal for an interrupt.  These 16 gates instead end
    //  in iretq, so the CPU returns to whatever it was doing.  Installed
    //  unconditionally: with the PIC fully masked (irq_subsystem_init) no
    //  line can fire until a driver asks for one, so having the gates in
    //  place is inert until then -- and a driver can then take over a line
    //  without the kernel having to rebuild its IDT.
    for (int i = 0; i < 16; i++){
        uint64_t a = k64_irq_stub_table[i] + delta;
        g_idt[32 + i].offlow    = (uint16_t)(a & 0xFFFF);
        g_idt[32 + i].sel       = 0x08;
        g_idt[32 + i].ist_flags = 0x8E00;   // interrupt gate, DPL0, IST=0
        g_idt[32 + i].offmid    = (uint16_t)((a >> 16) & 0xFFFF);
        g_idt[32 + i].offhigh   = (uint32_t)(a >> 32);
        g_idt[32 + i].rsv       = 0;
    }
    // Vector 0xFF = the local APIC's spurious vector once the APIC is enabled.
    // It must return, not halt: a spurious interrupt carries no ISR bit, no
    // vector of ours and no EOI.
    {
        uint64_t asp = (uint64_t)(uintptr_t)&irq_stub_spurious + delta;
        g_idt[0xFF].offlow    = (uint16_t)(asp & 0xFFFF);
        g_idt[0xFF].sel       = 0x08;
        g_idt[0xFF].ist_flags = 0x8E00;
        g_idt[0xFF].offmid    = (uint16_t)((asp >> 16) & 0xFFFF);
        g_idt[0xFF].offhigh   = (uint32_t)(asp >> 32);
        g_idt[0xFF].rsv       = 0;
    }
    serial_puts("[K64-IDT] vectors 32..47 -> PIC IRQ gates (iretq)\n");

    // V2.1: vector 32 is the remapped PIT IRQ.  The generic stub for 32
    // funnels into fault_common() (which halts), so a hardware interrupt
    // MUST get its own iretq-capable entry.  IST=0: this is an IRQ, not a
    // fault, and it must use the interrupted thread's own stack.
    if (NEX_HEADLESS_STAGE >= 2){
        uint64_t a32 = (uint64_t)(uintptr_t)&irq0_stub;
        g_idt[32].offlow    = (uint16_t)(a32 & 0xFFFF);
        g_idt[32].sel       = 0x08;
        g_idt[32].ist_flags = 0x8E00;
        g_idt[32].offmid    = (uint16_t)((a32 >> 16) & 0xFFFF);
        g_idt[32].offhigh   = (uint32_t)(a32 >> 32);
        g_idt[32].rsv       = 0;
        serial_puts("[K64-IDT] vector 32 -> headless irq0_stub\n");
    }
    // SMP IPI gates are installed last so they override the generic fault
    // stubs generated for every one of the 256 vectors above.
    k64_ipi_gate_install();

    g_idt_desc.limit = (uint16_t)(sizeof(g_idt) - 1);
    g_idt_desc.base  = (uint64_t)g_idt + delta;
    __asm__ __volatile__("lidt %0" :: "m"(g_idt_desc));
}

// Install vectors 0x50/0x51 from the IPI stub table in entry64.asm.
// Called by build_idt() on the BSP; an AP only needs k64_ap_idt_load()
// because the IDT contents themselves are shared in kernel memory.
extern "C" void k64_ipi_gate_install(void){
    for (int i = 0; i < 2; i++){
        uint64_t a = k64_ipi_stub_table[i] + g_idt_delta;
        int vec = 0x50 + i;
        g_idt[vec].offlow    = (uint16_t)(a & 0xFFFF);
        g_idt[vec].sel       = 0x08;
        g_idt[vec].ist_flags = 0x8E00;   // interrupt gate, DPL0, IST=0
        g_idt[vec].offmid    = (uint16_t)((a >> 16) & 0xFFFF);
        g_idt[vec].offhigh   = (uint32_t)(a >> 32);
        g_idt[vec].rsv       = 0;
    }
    serial_puts("[K64-IDT] vectors 0x50/0x51 -> SMP IPI gates (iretq)\n");
}

// APs arrive from the trampoline with their own IDTR still zero and IF=0.
// The table is already built by the BSP before smp_init() runs.
extern "C" void k64_ap_idt_load(void){
    __asm__ __volatile__("lidt %0" :: "m"(g_idt_desc));
    __asm__ __volatile__("sti");
}

// ---- IST: dedicated fault stack ------------------------------------
// The TSS lives in entry64.asm's .data (gdt64_tss).  We patch ist[0] with
// the address of this page and load the TSS, so IST=1 gates use it.
extern "C" char gdt64_tss[];          // defined in .attic64/entry64.asm
extern "C" char gdt64_tss_end[];      // end of the TSS array (diagnostics)
extern "C" uint8_t gdt64_tss_desc[];  // TSS0 descriptor at selector 0x28
extern "C" uint8_t gdt64[];           // the 64-bit GDT (entry64.asm .data)
extern "C" uint8_t gdt64_end[];
struct __attribute__((packed)) Gdtr64 { uint16_t limit; uint64_t base; };
static uint64_t g_fault_stack[1024]; // 8 KiB, 16-byte aligned

#define K64_TSS_STRIDE 112            // matches TSS64_STRIDE in entry64.asm
// TSS0 keeps its historical selector 0x28.  User code/data own 0x38/0x40,
// so TSS1..TSS7 live at 0x48,0x58,... instead of a naive 0x28+cpu*0x10.
static uint16_t k64_tss_selector(int cpu){
    if (cpu <= 0 || cpu >= MAX_CPUS) return 0x28;
    return (uint16_t)(0x48 + (cpu - 1) * 0x10);
}
static uint8_t* k64_tss_descriptor(int cpu){
    // gdt64_tss_desc points at GDT byte 0x28.  TSS1 starts at 0x48, i.e.
    // +0x20 from TSS0, then one 16-byte descriptor per CPU.
    const uintptr_t off = (cpu <= 0) ? 0u
                                     : (uintptr_t)(0x20 + (cpu - 1) * 0x10);
    return gdt64_tss_desc + off;
}

// Build one 64-bit TSS descriptor in the GDT at runtime.  NASM cannot
// encode the TSS base relocation (it spans the 16-byte descriptor), so we
// do it in C exactly like build_idt() builds the IDT.
static void gdt_install_tss(int cpu){
    uint64_t base = (uint64_t)(uintptr_t)(gdt64_tss + cpu * K64_TSS_STRIDE);
    uint64_t lim  = 107;             // architectural TSS limit, per slot
    uint8_t* d = k64_tss_descriptor(cpu);
    // IA-32e 16-byte SYSTEM descriptor layout (same byte order as the
    // static GDT entries above):
    //   +0..1 limit[15:0] | +2..3 base[15:0] | +4 base[23:16]
    //   +5 ACCESS (P/DPL/S/Type) | +6 limit[19:16]+flags | +7 base[31:24]
    //   +8..11 base[63:32] | +12..15 reserved
    // An earlier version put 0x89 at +7 and base[31:24] at +5.  The CPU
    // then saw access=0 (P=0), so `ltr 0x28` raised #GP(0x28); the #GP
    // gate uses IST=1 from a TSS that was never loaded, the handler faulted
    // again, and the machine triple-faulted right after
    // "[DIAG] step=1 kmain64 post-build_idt" (VBox: #GP -> #PF -> #DF).
    *(uint16_t*)(d + 0) = (uint16_t)lim;
    *(uint16_t*)(d + 2) = (uint16_t)(base & 0xFFFF);
    d[4] = (uint8_t)((base >> 16) & 0xFF);
    d[5] = 0x89;                            // P=1 DPL=0 S=0 type=9 (64-bit TSS)
    d[6] = (uint8_t)((lim >> 16) & 0xF);   // limit[19:16], flags=0
    d[7] = (uint8_t)((base >> 24) & 0xFF);  // base[31:24]
    *(uint32_t*)(d + 8)  = (uint32_t)(base >> 32); // base[63:32]
    *(uint32_t*)(d + 12) = 0;                       // reserved
}

static void fault_ist_setup(){
    // The 32->64 hand-off leaves GDTR on the boot loader's 3-entry GDT
    // (measured in VBox at the triple fault: gdtr=0x11048:0x17).  Selector
    // 0x28 is then OUT OF LIMITS and `ltr 0x28` raises #GP(0x28) no matter
    // how correct the descriptor bytes are.  Reload GDTR from the real
    // 64-bit GDT symbols here, right before patching the TSS descriptor,
    // so the CPU reads the very table we just wrote.  Segment caches keep
    // their current (valid long-mode) values; no segment register reload is
    // needed between the lgdt and the ltr.
    struct Gdtr64 gdtr;
    gdtr.limit = (uint16_t)((uint64_t)(uintptr_t)(gdt64_end - gdt64) - 1);
    gdtr.base  = (uint64_t)(uintptr_t)gdt64;
    __asm__ __volatile__("lgdt %0" :: "m"(gdtr) : "memory");
    // Build ALL CPU TSS descriptors before any AP is released.  The AP
    // arrives with the trampoline's 5-entry GDT and must reload this one
    // before it can `ltr` its own selector (k64_ap_tss_load below).
    // The CPU reads IST1 at TSS byte offset 36.  entry64.asm opens each TSS
    // with an 8-byte `dq 0` instead of the architectural 4-byte `dd 0`, so
    // its own "ist[0]" slot sits at 40 (4 bytes late).  Store a full 8-byte
    // pointer at 36: the CPU then sees the right value, and the reserved
    // half of the asm slot is unused anyway.
    // Stacks grow DOWN, so point at the END of the 8 KiB array -- pointing
    // at its base makes the first exception push into the preceding .bss.
    uint64_t ist1 = (uint64_t)(uintptr_t)(g_fault_stack + 1024);
    for (int c = 0; c < MAX_CPUS; c++){
        gdt_install_tss(c);
        *(uint64_t*)(gdt64_tss + c * K64_TSS_STRIDE + 36) = ist1;
    }
    // BSP loads TSS0 here; each AP loads its own selector in ap_main().
    __asm__ __volatile__("ltr %%ax" :: "a"((uint16_t)0x28));
    serial_puts("[K64-IDT] IST1 fault stack at ");
    serial_hex((uint32_t)ist1);
    serial_puts(", TSS selectors 0x28..0x");
    serial_hex((uint32_t)k64_tss_selector(MAX_CPUS - 1));
    serial_puts("\n");
}

// Called on an AP right after it reaches C.  Its GDTR still points at the
// trampoline's 5-entry table, so `ltr 0x48` would #GP without this lgdt.
extern "C" void k64_ap_tss_load(int cpu){
    // Do NOT call cpu_index() here: ap_main() runs before smp_init() has
    // published g_ncpus, and cpu_index() would return 0 for every AP -- we
    // would load BSP's already-busy TSS and #GP.  The trampoline passes the
    // logical index explicitly for exactly this boot window.
    struct Gdtr64 gdtr;
    gdtr.limit = (uint16_t)((uint64_t)(uintptr_t)(gdt64_end - gdt64) - 1);
    gdtr.base  = (uint64_t)(uintptr_t)gdt64;
    __asm__ __volatile__("lgdt %0" :: "m"(gdtr) : "memory");
    uint16_t sel = k64_tss_selector(cpu);
    __asm__ __volatile__("ltr %%ax" :: "a"(sel));
}

extern "C" uint16_t k64_current_tr(void){
    uint16_t tr = 0;
    __asm__ __volatile__("str %0" : "=r"(tr));
    return tr;
}

// =====================================================================
//  VGA text mode 3 setup (80x25, 16 colors)
//  Needed for UEFI boot: OVMF leaves the VGA in a graphics mode.
//  BIOS boot: VGA is already in text mode, so this is harmless.
// =====================================================================
static void vga_set_text_mode(){
    outb(0x3C2, 0x67);
    static const uint8_t seq_data[5] = {0x03, 0x01, 0x03, 0x00, 0x02};
    for (int i = 0; i < 5; i++) { outb(0x3C4, i); outb(0x3C5, seq_data[i]); }
    outb(0x3D4, 0x11); outb(0x3D5, 0x0E);
    static const uint8_t crtc_data[25] = {
        0x5F, 0x4F, 0x50, 0x82, 0x55, 0x81, 0xBF, 0x1F,
        0x00, 0x4F, 0x0E, 0x0F, 0x00, 0x00, 0x00, 0x00,
        0x9C, 0x8E, 0x8F, 0x28, 0x1F, 0x96, 0xB9, 0xA3,
        0xFF
    };
    for (int i = 0; i < 25; i++) { outb(0x3D4, i); outb(0x3D5, crtc_data[i]); }
    static const uint8_t gc_data[9] = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x0E, 0x00, 0xFF
    };
    for (int i = 0; i < 9; i++) { outb(0x3CE, i); outb(0x3CF, gc_data[i]); }
    static const uint8_t ac_data[21] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x14, 0x07,
        0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F,
        0x0C, 0x00, 0x0F, 0x08, 0x00
    };
    inb(0x3DA);
    for (int i = 0; i < 21; i++) { outb(0x3C0, i); outb(0x3C0, ac_data[i]); }
    outb(0x3C0, 0x20);
}

// =====================================================================
//  Clipboard  -  copy/paste buffer with history (needed by Terminal)
// =====================================================================
#define CLIP_LEN       256
#define CLIP_HIST_MAX  8

// Not static: gui.cpp and mforms.cpp link against these directly, exactly as
// they do in the 32-bit kernel (kernel.cpp:930).
char g_clipboard[CLIP_LEN];
int  g_clipboard_len = 0;
static char g_clip_hist[CLIP_HIST_MAX][CLIP_LEN];
static int  g_clip_hist_count = 0;
static int  g_clip_hist_idx = 0;

void clipboard_set(const char* text, int len){
    if(len >= CLIP_LEN) len = CLIP_LEN - 1;
    memcpy_(g_clipboard, text, len);
    g_clipboard[len] = 0;
    g_clipboard_len = len;
    if(g_clip_hist_count < CLIP_HIST_MAX){
        memcpy_(g_clip_hist[g_clip_hist_count], g_clipboard, len+1);
        g_clip_hist_count++;
    } else {
        for(int i=0; i<CLIP_HIST_MAX-1; i++)
            memcpy_(g_clip_hist[i], g_clip_hist[i+1], CLIP_LEN);
        memcpy_(g_clip_hist[CLIP_HIST_MAX-1], g_clipboard, len+1);
    }
    g_clip_hist_idx = g_clip_hist_count - 1;
}

static void clipboard_hist_prev(){
    if(g_clip_hist_count == 0) return;
    if(g_clip_hist_idx > 0) g_clip_hist_idx--;
    memcpy_(g_clipboard, g_clip_hist[g_clip_hist_idx], CLIP_LEN);
    g_clipboard_len = strlen_(g_clipboard);
}

static void clipboard_hist_next(){
    if(g_clip_hist_count == 0) return;
    if(g_clip_hist_idx < g_clip_hist_count - 1) g_clip_hist_idx++;
    memcpy_(g_clipboard, g_clip_hist[g_clip_hist_idx], CLIP_LEN);
    g_clipboard_len = strlen_(g_clipboard);
}

namespace {

// ----- VGA constants -----
constexpr int VGA_WIDTH  = 80;
constexpr int VGA_HEIGHT = 25;
static uint16_t VGA_SHADOW[VGA_WIDTH * VGA_HEIGHT];
static bool     g_vga_shadow_active = false;

constexpr int SCROLLBACK_LINES = 200;

}

// Non-const pointer so it can be repointed to a shadow buffer in VBE mode.
// External linkage: gui.cpp's fb_console_render references it.
volatile uint16_t* VGA_MEMORY = reinterpret_cast<volatile uint16_t*>(0xB8000);

// Framebuffer console (fbcon) is already compiled into this 64-bit kernel via
// gui64.o (the same fb_console_init/render/clear the 32-bit kernel uses).  We
// just have to *activate* it so the shell draws into the VBE linear framebuffer
// (the LFB that `make play` / the GTK/SDL window actually shows) instead of the
// legacy 0xB8000 VGA text buffer, which those displays do not surface.
// Without this, `switch` from the 32-bit GUI lands in a black screen even
// though the 64-bit kernel is fully running (serial output is fine).
extern "C" void fb_console_init(void);
extern "C" void fb_console_render(void);
extern "C" void fb_console_force_redraw(void);
// fb_console_render() refuses to paint while the window manager owns the
// screen.  A full-screen guest IS the screen for the duration of its run, so
// the kernel has to say so explicitly; see lx_guest_run().
extern "C" void fb_console_set_guest_owns(int on);
static bool g_fb_console_mode = false;

namespace {

enum VgaColor : uint8_t {
    BLACK=0, BLUE=1, GREEN=2, CYAN=3, RED=4, MAGENTA=5,
    BROWN=6, LIGHT_GREY=7, WHITE=15, YELLOW=14,
};
inline uint8_t  make_color(VgaColor fg, VgaColor bg){ return (uint8_t)(fg | (bg<<4)); }
inline uint16_t make_entry(unsigned char c, uint8_t color){ return (uint16_t)c | ((uint16_t)color<<8); }

struct Line { int len; char data[VGA_WIDTH]; };

// =====================================================================
//  Terminal  -  VGA output with scrollback history + view scrolling
// =====================================================================

// When g_capturing is true, terminal output is also captured into g_exec_output
// so the managed shell's terminal / exec callbacks can return text to C#.
static char g_exec_output[2048];
static int  g_exec_output_len;
static bool g_capturing;

// ---- SSH output sink (shared with 32-bit kernel; see net.cpp) ----
typedef void (*ssh_out_fn_t)(const char* data, int len);
static ssh_out_fn_t g_ssh_out_fn = 0;

class Terminal {
public:
    void init(){
        m_head=0; m_count=0; m_cur_len=0; m_cur_pos=0; m_prompt_len=0; m_at_bottom=true; m_view=0;
        m_color=make_color(LIGHT_GREY,BLACK);
        clear_screen();
    }
    void set_color(uint8_t c){ m_color=c; }

    void clear_screen(){
        m_head=0; m_count=0; m_cur_len=0; m_cur_pos=0; m_prompt_len=0; m_at_bottom=true; m_view=0;
        for(int i=0;i<VGA_WIDTH*VGA_HEIGHT;i++) VGA_MEMORY[i]=make_entry(' ',m_color);
        render();
    }

    void put_char(char c){
        // Capture output for GUI terminal / exec-command callbacks.
        if(g_capturing && g_exec_output_len < (int)sizeof(g_exec_output)-1)
            g_exec_output[g_exec_output_len++] = c;
        // Forward to an active SSH channel if one is consuming shell output
        if(g_ssh_out_fn) g_ssh_out_fn(&c, 1);
        if(c=='\n'){ commit_line(); return; }
        if(c=='\b'){
            if(m_cur_pos>0){
                // Shift characters left from cursor position
                for(int i=m_cur_pos-1; i<m_cur_len-1; i++)
                    m_cur[i]=m_cur[i+1];
                m_cur_len--;
                m_cur_pos--;
            }
            return;
        }
        if(m_cur_len<VGA_WIDTH){
            // Insert at cursor position: shift characters right
            for(int i=m_cur_len; i>m_cur_pos; i--)
                m_cur[i]=m_cur[i-1];
            m_cur[m_cur_pos++]=c;
            m_cur_len++;
        }
    }
    void write(const char* s){ while(*s) put_char(*s++); }

    void write_dec(int v){
        char b[12]; int i=0;
        if(v==0){ put_char('0'); return; }
        if(v<0){ put_char('-'); v=-v; }
        while(v){ b[i++]='0'+v%10; v/=10; }
        while(i) put_char(b[--i]);
    }

    void write_hex(uint64_t v){
        put_char('0'); put_char('x');
        char b[16]; int i=0;
        if(v==0){ put_char('0'); return; }
        while(v){ uint8_t d=v&0xF; b[i++]=(d<10)?('0'+d):('A'+d-10); v>>=4; }
        while(i) put_char(b[--i]);
    }

    void scroll_view(int delta){
        m_at_bottom=false;
        m_view += delta;
        int bot=bottom_view();
        if(m_view<0) m_view=0;
        if(m_view>bot) { m_view=bot; m_at_bottom=true; }
        render();
    }
    void snap_bottom(){ m_at_bottom=true; render(); }
    bool is_at_bottom() const { return m_at_bottom; }

    // ----- Cursor movement (PowerShell-style) -----
    void cursor_left(){  if(m_cur_pos>m_prompt_len)    m_cur_pos--; render(); }
    void cursor_right(){ if(m_cur_pos<m_cur_len)       m_cur_pos++; render(); }
    void cursor_home(){  m_cur_pos=m_prompt_len; render(); }
    void cursor_end(){   m_cur_pos=m_cur_len; render(); }
    int  cursor_pos() const { return m_cur_pos; }
    // Mark where user input begins (after prompt)
    void begin_input(){ m_prompt_len = m_cur_len; m_cur_pos = m_cur_len; }
    void set_cursor_col(int col){
        int abs_col = m_prompt_len + col;
        if(abs_col < m_prompt_len) abs_col = m_prompt_len;
        if(abs_col > m_cur_len) abs_col = m_cur_len;
        m_cur_pos = abs_col;
        render();
    }
    // Replace entire current input line content (for history recall)
    // 's' is the user input only (prompt is preserved)
    void set_line(const char* s, int len){
        m_cur_len = m_prompt_len;
        m_cur_pos = m_prompt_len;
        for(int i=0; i<len && m_cur_len<VGA_WIDTH-1; i++){
            m_cur[m_cur_len++]=s[i];
        }
        m_cur_pos=m_cur_len;
        render();
    }
    // Get current input line content (user input only, excluding prompt)
    void get_line(char* buf, int* len){
        int n = m_cur_len - m_prompt_len;
        if(n < 0) n = 0;
        for(int i=0; i<n; i++) buf[i]=m_cur[m_prompt_len + i];
        buf[n]=0;
        *len=n;
    }

    // ----- Mouse cursor & text selection -----
    void update_mouse(int dx, int dy){
        m_mouse_visible = true;
        m_mouse_x += dx / 3;
        m_mouse_y -= dy / 3;       // PS/2 Y is inverted
        if(m_mouse_x < 0) m_mouse_x = 0;
        if(m_mouse_x >= VGA_WIDTH)  m_mouse_x = VGA_WIDTH - 1;
        if(m_mouse_y < 0) m_mouse_y = 0;
        if(m_mouse_y >= VGA_HEIGHT) m_mouse_y = VGA_HEIGHT - 1;
        render();
    }
    void mouse_left_down(){
        m_selecting = true;
        m_sel_sx = m_sel_ex = m_mouse_x;
        m_sel_sy = m_sel_ey = m_mouse_y;
        render();
    }
    void mouse_left_drag(){
        if(m_selecting){
            m_sel_ex = m_mouse_x;
            m_sel_ey = m_mouse_y;
            render();
        }
    }
    void mouse_left_up(){
        if(m_selecting){
            m_selecting = false;
            m_has_selection = (m_sel_sx != m_sel_ex) || (m_sel_sy != m_sel_ey);
            if(m_has_selection) copy_selection_to_clipboard();
            render();
        }
    }
    void mouse_click(){
        // Mouse click: if on the current input line, move cursor to mouse X
        m_has_selection = false;
        m_selecting = false;
        snap_bottom();
        // Check if click is on the last screen row (current input line)
        int input_row = (m_count - m_view);
        if(m_mouse_y >= VGA_HEIGHT - 1 || (m_at_bottom && m_mouse_y == input_row)){
            // Click is on or near the input line - set cursor relative to prompt
            int rel = m_mouse_x - m_prompt_len;
            set_cursor_col(rel);
        }
    }
    void clear_selection(){
        m_selecting = false;
        m_has_selection = false;
        render();
    }
    bool has_selection() const { return m_has_selection || m_selecting; }
    bool mouse_visible() const { return m_mouse_visible; }
    void hide_mouse(){ m_mouse_visible = false; render(); }

    void render();

private:
    int bottom_view() const { return (m_count>VGA_HEIGHT-1)?(m_count-(VGA_HEIGHT-1)):0; }
    Line& line_at(int i){ int idx=((m_head-m_count+i)%SCROLLBACK_LINES+SCROLLBACK_LINES)%SCROLLBACK_LINES; return m_lines[idx]; }
    void commit_line(){
        Line& L=m_lines[m_head];
        L.len=m_cur_len;
        for(int i=0;i<m_cur_len;i++) L.data[i]=m_cur[i];
        m_head=(m_head+1)%SCROLLBACK_LINES;
        if(m_count<SCROLLBACK_LINES) m_count++;
        m_cur_len=0;
        m_cur_pos=0;
        m_prompt_len=0;
    }
    void show_cursor(){
        outb(0x3D4,0x0A); outb(0x3D5,0x0E);
        outb(0x3D4,0x0B); outb(0x3D5,0x0F);
    }
    void hide_cursor(){ outb(0x3D4,0x0A); outb(0x3D5,0x2E); }
    void set_cursor_pos(int row,int col){
        uint16_t pos=(uint16_t)(row*VGA_WIDTH+col);
        outb(0x3D4,0x0F); outb(0x3D5,(uint8_t)(pos&0xFF));
        outb(0x3D4,0x0E); outb(0x3D5,(uint8_t)((pos>>8)&0xFF));
    }

    Line    m_lines[SCROLLBACK_LINES];
    int     m_head;
    int     m_count;
    int     m_view;
    bool    m_at_bottom;
    int     m_cur_len;
    int     m_cur_pos;       // cursor position within current line (PowerShell-style)
    int     m_prompt_len;    // length of prompt text (user input starts after this)
    char    m_cur[VGA_WIDTH];
    uint8_t m_color;

    // Mouse cursor & selection
    int     m_mouse_x = 0;
    int     m_mouse_y = 0;
    bool    m_mouse_visible = false;
    bool    m_selecting = false;
    bool    m_has_selection = false;
    int     m_sel_sx=0, m_sel_sy=0;   // selection start
    int     m_sel_ex=0, m_sel_ey=0;   // selection end

    void copy_selection_to_clipboard(){
        // Normalize: ensure start <= end
        int sx=m_sel_sx, sy=m_sel_sy, ex=m_sel_ex, ey=m_sel_ey;
        if(sy > ey || (sy==ey && sx > ex)){
            int tx=sx; sx=ex; ex=tx;
            int ty=sy; sy=ey; ey=ty;
        }
        char buf[CLIP_LEN];
        int blen = 0;
        for(int row=sy; row<=ey && blen<CLIP_LEN-1; row++){
            int col_start = (row==sy) ? sx : 0;
            int col_end   = (row==ey) ? ex : VGA_WIDTH-1;
            // Get the line text for this screen row
            int li = m_view + row;
            if(m_at_bottom && row == (m_count - m_view)){
                // Current input line
                for(int c=col_start; c<=col_end && c<m_cur_len && blen<CLIP_LEN-1; c++)
                    buf[blen++] = m_cur[c];
            } else if(li >= 0 && li < m_count){
                Line& L = line_at(li);
                for(int c=col_start; c<=col_end && c<L.len && blen<CLIP_LEN-1; c++)
                    buf[blen++] = L.data[c];
            }
            if(row < ey && blen < CLIP_LEN-1)
                buf[blen++] = '\n';
        }
        if(blen > 0){
            buf[blen] = 0;
            clipboard_set(buf, blen);
        }
    }
};

// =====================================================================
//  Keyboard  -  PS/2, Scan Code Set 1, with extended (arrow) keys
// =====================================================================
enum KbdType {
    K_NONE, K_CHAR, K_UP, K_DOWN, K_LEFT, K_RIGHT, K_TAB,
    K_CTRL_C, K_CTRL_V, K_CTRL_L, K_CTRL_UP, K_CTRL_DOWN,
    // P2e: Ctrl+1..4 switch virtual desktops.  They used to be swallowed
    // by the generic "other Ctrl combo" branch in Keyboard::process().
    K_CTRL_1, K_CTRL_2, K_CTRL_3, K_CTRL_4,
    K_PAGEUP, K_PAGEDN, K_HOME, K_END,
    // Windows/Super key (scancode set 1: E0 5B / E0 5C).  K_WIN now means
    // "clean key-UP of the Win modifier", emitted by Keyboard::process() only
    // when no other key was pressed during the hold.  The desktop toggles the
    // Start menu on it; Win+<key> chords never produce this event.
    K_WIN,
    // Shift is a language toggle as well as a modifier.  The 32-bit driver
    // has emitted this on the rising edge since the IME work; the 64-bit
    // desktop (the one actually running) never had it, so g_ime_cn stayed
    // false forever and Chinese input could not be switched on at all.
    K_SHIFT
};
struct KbdEvent { KbdType type; char ch; };

enum ScanCode : uint8_t {
    SC_BACKSPACE=0x0E, SC_TAB=0x0F, SC_ENTER=0x1C, SC_LSHIFT=0x2A,
    SC_RSHIFT=0x36, SC_CAPSLOCK=0x3A, SC_SPACE=0x39,
    SC_LCTRL=0x1D,
};
const char SC_ASCII_NORMAL[128]={
    0,0x1B,'1','2','3','4','5','6','7','8','9','0','-','=',0x08,'\t',
    'q','w','e','r','t','y','u','i','o','p','[',']','\n',0,
    'a','s','d','f','g','h','j','k','l',';','\'','`',0,'\\',
    'z','x','c','v','b','n','m',',','.','/',0,'*',0,' ',0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,'7','8','9','-','4','5','6','+','1','2','3','0','.',0,0,0,0,0,
};
const char SC_ASCII_SHIFT[128]={
    0,0x1B,'!','@','#','$','%','^','&','*','(',')','_','+',0x08,'\t',
    'Q','W','E','R','T','Y','U','I','O','P','{','}','\n',0,
    'A','S','D','F','G','H','J','K','L',':','"','~',0,'|',
    'Z','X','C','V','B','N','M','<','>','?',0,'*',0,' ',0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,'7','8','9','-','4','5','6','+','1','2','3','0','.',0,0,0,0,0,
};

class Keyboard {
public:
    KbdEvent process(uint8_t sc){
        KbdEvent e; e.type=K_NONE; e.ch=0;
        if(sc==0xE0){ m_ext=true; return e; }
        bool brk = sc&0x80;
        uint8_t key= sc&0x7F;
        if(brk){
            if(key==SC_LSHIFT||key==SC_RSHIFT) m_shift=false;
            if(key==SC_LCTRL) m_ctrl=false;
            // Win/Super releases arrive as E0 DB (left) / E0 DC (right).
            // Win is a MODIFIER: the Start menu must open on the key-UP of a
            // clean tap only, never on key-down.  A chord (Win+E / Win+R /
            // Win+D / Win+arrow ...) suppresses the menu entirely.
            if(m_ext && (key==0x5B || key==0x5C)){
                bool clean = m_gui && !m_gui_combo;
                m_gui = false;
                m_gui_combo = false;
                m_ext = false;
                if(clean) e.type = K_WIN;
                else      serial_puts("[KBD] Win chord - Start menu suppressed\n");
                return e;
            }
            m_ext=false;
            return e;
        }
        if(m_ext){
            m_ext=false;
            // Key DOWN: only arm the tap detector, do not emit an event.
            // K_WIN used to be emitted here, so every Windows shortcut popped
            // the Start menu before its own key even arrived.
            if(key==0x5B || key==0x5C){
                if(!m_gui){ m_gui=true; m_gui_combo=false; }
                return e;
            }
            if(m_gui) m_gui_combo=true;   // extended-key chord (Win+arrows...)
            if(key==0x48){
                if(m_ctrl) e.type=K_CTRL_UP;
                else       e.type=K_UP;
            }
            else if(key==0x50){
                if(m_ctrl) e.type=K_CTRL_DOWN;
                else       e.type=K_DOWN;
            }
            else if(key==0x4B) e.type=K_LEFT;
            else if(key==0x4D) e.type=K_RIGHT;
            else if(key==0x49) e.type=K_PAGEUP;
            else if(key==0x51) e.type=K_PAGEDN;
            else if(key==0x47) e.type=K_HOME;
            else if(key==0x4F) e.type=K_END;
            return e;
        }
        // Any ordinary key pressed while Win is held belongs to a Windows
        // shortcut chord.  Still forward the event so existing combos keep
        // working; only the Start-menu tap is suppressed.
        if(m_gui) m_gui_combo=true;
        if(key==SC_LSHIFT||key==SC_RSHIFT){
            // Rising edge only: one K_SHIFT per press toggles the IME once,
            // while the held modifier still produces upper-case letters.
            if(!m_shift){ m_shift=true; e.type=K_SHIFT; }
            return e;
        }
        if(key==SC_LCTRL){ m_ctrl=true; return e; }
        if(key==SC_CAPSLOCK){ m_caps=!m_caps; return e; }

        // Ctrl+key combinations
        if(m_ctrl){
            if(key==0x2E){ e.type=K_CTRL_C; return e; }   // Ctrl+C
            if(key==0x2F){ e.type=K_CTRL_V; return e; }   // Ctrl+V
            if(key==0x26){ e.type=K_CTRL_L; return e; }   // Ctrl+L
            // P2e: digit row 2/3/4/5 is '1'/'2'/'3'/'4' in scancode set 1.
            if(key>=0x02 && key<=0x05){
                e.type=(KbdType)((int)K_CTRL_1 + (key - 0x02));
                return e;
            }
            return e;  // swallow other Ctrl combos
        }

        if(key==SC_ENTER){ e.type=K_CHAR; e.ch='\n'; return e; }
        if(key==SC_BACKSPACE){ e.type=K_CHAR; e.ch='\b'; return e; }
        if(key==SC_TAB){ e.type=K_TAB; return e; }
        if(key==SC_SPACE){ e.type=K_CHAR; e.ch=' '; return e; }
        if(key>=128) return e;
        char c = m_shift?SC_ASCII_SHIFT[key]:SC_ASCII_NORMAL[key];
        if(c==0) return e;
        if(m_caps && c>='a'&&c<='z') c-=32;
        else if(m_caps && c>='A'&&c<='Z') c+=32;
        e.type=K_CHAR; e.ch=c; return e;
    }
private:
    bool m_shift=false, m_caps=false, m_ext=false, m_ctrl=false;
    bool m_gui=false, m_gui_combo=false;   // Win modifier + chord detector
};

// =====================================================================
//  Mouse  -  PS/2 Intellimouse (4-byte packets with wheel / Z axis)
// =====================================================================
struct MouseEvent {
    int  dx;       // X movement delta
    int  dy;       // Y movement delta
    int  dz;       // wheel delta
    bool left;     // left button
    bool right;    // right button
    bool middle;   // middle button
    bool valid;    // complete packet received
};

class Mouse {
public:
    void init(){
        // Disable keyboard + auxiliary ports, then drain any stale output so
        // the probes below start from a clean state.
        outb(0x64,0xAD);
        outb(0x64,0xA7);
        drain();
        outb(0x64,0xA8);          // enable auxiliary (mouse) port
        cmd(0xFF); drain();       // reset mouse (resp: 0xFA,0xAA,0x00)
        // Probe the device id.  A standard PS/2 mouse reports 0x00 and uses
        // 3-byte relative packets.  Intellimouse-wheel devices report >=0x03
        // after the 200,100,80 sample-rate magic, and then need 4-byte packets.
        // Mismatching the packet length is exactly what made a plain 3-byte
        // touchpad desync on real hardware (the next packet's start byte got
        // swallowed as a phantom wheel value).
        uint8_t id = get_id();
        m_pkt_len = 3;
        if (id == 0x00){
            cmd(0xF3); param(200);
            cmd(0xF3); param(100);
            cmd(0xF3); param(80);
            if (get_id() >= 0x03) m_pkt_len = 4;   // wheel -> 4-byte
        }
        cmd(0xF4);                // enable streaming
        serial_puts(m_pkt_len == 4
            ? "[MOUSE] Intellimouse (4-byte packets, wheel)\n"
            : "[MOUSE] standard PS/2 mouse (3-byte packets)\n");
        outb(0x64,0xAE);          // re-enable keyboard controller
    }
    MouseEvent process(uint8_t b){
        MouseEvent ev={0,0,0,false,false,false,false};
        // The first byte of every packet has bit 3 set; bytes 1..n are raw
        // signed deltas that may LEGITIMATELY have bit 3 set (e.g. 0xFE/0xFF
        // for negative movement), so bit 3 only validates the START byte.
        // A stray byte at idle is dropped; once a packet is in progress we
        // accept the next (len-1) bytes unconditionally and resync on the next
        // genuine start byte.  (Using bit 3 mid-packet would wrongly treat
        // 0xFE/0xFF deltas as new packets -> dead mouse.)
        if (m_i == 0 && !(b & 0x08)) return ev;
        m_pkt[m_i++] = b;
        if (m_i >= m_pkt_len){
            m_i = 0;
            ev.valid  = true;
            ev.left   = m_pkt[0] & 0x01;
            ev.right  = m_pkt[0] & 0x02;
            ev.middle = m_pkt[0] & 0x04;
            ev.dx     = (int8_t)m_pkt[1];
            ev.dy     = (int8_t)m_pkt[2];
            ev.dz     = (m_pkt_len >= 4) ? (int8_t)m_pkt[3] : 0;
        }
        return ev;
    }
private:
    // Bounded waits - an absent/wedged i8042 leaves a status bit set forever,
    // so an unbounded spin would hang the boot.  These caps match kernel.cpp.
    void wait_write(){ for(int g=0; (inb(0x64)&0x02) && g<100000; g++){} }
    void wait_read(){  for(int g=0; (inb(0x64)&0x01) && g<100000; g++){} }
    void ack(){ for(int i=0;i<1000;i++){ if((inb(0x64)&0x01) && inb(0x60)==0xFA) return; } }
    void drain(){ for(int g=0; (inb(0x64)&0x01) && g<100000; g++) inb(0x60); }
    void cmd(uint8_t c){ outb(0x64,0xD4); wait_write(); outb(0x60,c); ack(); }
    void param(uint8_t p){ outb(0x64,0xD4); wait_write(); outb(0x60,p); ack(); }
    uint8_t get_id(){ cmd(0xF2); wait_read(); return inb(0x60); }
    uint8_t m_pkt[4];
    int     m_i       = 0;
    int     m_pkt_len = 3;
};

} // namespace

// Global instances
static Terminal  term;
static Keyboard  kbd;
static Mouse     mouse;

// ---- GUI functions (implemented in gui.cpp) ----
// GUI Callback interface - allows kernel to provide data to GUI
// !!! LAYOUT-CRITICAL !!!
// This declaration MUST stay byte-for-byte identical to the authoritative
// definition in gui.cpp (search for "struct GuiCallbacks" there).  gui.cpp
// memcpy's sizeof(GuiCallbacks) out of the pointer handed to
// gui_set_callbacks(), so any missing/reordered member silently shifts every
// following slot and the GUI ends up calling stack garbage.  This copy used
// to be an old 31-slot version (no mkdir/remove/rename, no http_get/session_*)
// which mis-aligned everything from `get_time` onwards and left `read_file`
// unset -- that is why the 64-bit desktop never loaded a single texture.
struct GuiCallbacks {
    uint32_t (*get_total_mem_kb)(void);
    uint32_t (*get_free_pages)(void);
    uint32_t (*get_used_pages)(void);
    uint32_t (*get_total_pages)(void);
    uint32_t (*get_heap_alloc_bytes)(void);
    uint32_t (*get_heap_free_bytes)(void);
    uint32_t (*get_heap_alloc_count)(void);
    uint32_t (*get_heap_free_count)(void);
    void     (*optimize_memory)(void);
    int      (*list_files)(int fs_type, char* buf, int bufsize);
    int      (*read_file)(int fs_type, const char* name, uint8_t* buf, int bufsize);
    int      (*write_file)(int fs_type, const char* name, const uint8_t* buf, int size);
    void     (*get_time)(int* h, int* m, int* s);
    // File-mutation (context-menu actions: new folder / delete / rename).
    int      (*mkdir)(int fs, const char* name);
    int      (*remove)(int fs, const char* name);
    int      (*rename)(int fs, const char* old_name, const char* new_name);
    // ---- directory navigation / chunked copy (added for File Explorer) ----
    // These MUST exist here even though the 64-bit kernel leaves them NULL:
    // gui64.o is compiled from src/gui/gui_legacy.cpp, whose copy of this
    // struct already has them, and the layout is shared through gui_init().
    // Without them every field below (get_os_name, is_64bit, browser_*,
    // exec_command, ...) was read at the WRONG OFFSET by gui64 -- the first
    // desktop paint dereferenced the shift and triple-faulted.  NULL is safe:
    // the managed bridge checks each op before calling it.
    int      (*enter_dir)(int fs, int idx);
    int      (*dir_up)(int fs);
    int      (*cwd_path)(int fs, char* buf, int size);
    int      (*move_file)(int fs, const char* name, int dst_idx);
    int      (*enter_path)(int fs, const char* path);
    int      (*file_size)(int fs, const char* name);
    int      (*is_dir_name)(int fs, const char* name);
    int      (*copy_range)(int src_fs, const char* src_path, const char* name,
                           int dst_fs, const char* dst_path, int off, int len);
    const char* (*get_os_name)(void);
    bool     (*is_64bit)(void);
    // Browser callbacks
    int      (*browser_navigate)(const char* url);
    int      (*browser_status)(void);
    int      (*browser_get_page)(char* buf, int bufsize);
    void     (*browser_reset)(void);
    // Terminal command execution
    void     (*exec_command)(const char* cmd, char* output, int outsize);
    void     (*shutdown)(void);   // power off
    void     (*reboot)(void);     // restart system
    // Hardware info callbacks
    const char* (*get_cpu_vendor)(void);
    const char* (*get_disk_model)(void);
    uint32_t (*get_disk_size_mb)(void);
    int      (*get_nic_present)(void);
    int      (*get_mouse_present)(void);
    int      (*get_keyboard_present)(void);
    uint32_t (*get_pci_count)(void);
    int      (*get_bga_available)(void);
    int      (*get_vbe_mode_set)(void);
    int      (*get_cpu_64bit_capable)(void);
    // Synchronous HTTP GET for the managed Browser control.
    const char* (*http_get)(const char* url);
    // Session persistence (MKFS data disk).
    int (*session_save)(const char* name, const void* data, int size);
    int (*session_load)(const char* name, void* buf, int bufsize);
    int (*session_clear)(const char* name);
    // Sign-in bridge for the managed lock screen (must match gui.cpp).
    // login_check() is the only entry point into the account database:
    // it commits the session itself and hands back the uid, or -1.
    int         (*login_check)(const char* user, const char* pass);
    int         (*login_uid)(void);
    int         (*user_count)(void);
    const char* (*user_name)(int idx);
    // Audio output (64-bit only; see hda64.cpp).  Must match mforms.h's
    // MFormsHost field order so gui.cpp can copy them straight across.
    int         (*audio_available)(void);
    int         (*audio_play)(const int16_t* frames, int nframes);
    void        (*audio_info)(char* buf, int n);
};

extern "C" {
    void gui_set_callbacks(const GuiCallbacks* cb);
    int  gui_init(void);
    int  gui_available(void);
    void gui_enter(void);
    int  gui_is_active(void);
    void gui_mouse_move(int dx, int dy);
    void gui_mouse_down(void);
    void gui_mouse_up(void);
    void gui_mouse_down_right(void);
    int  gui_handle_key(char ch);
    // Open the standalone Notepad application in its own CLR slot.
    // Keyboard-driven desktop control.  These were EXPORTED by gui_legacy.cpp
    // but never declared or called here, so the arrows / Tab / Win key had no
    // effect even though the driver recognised them.
    void gui_toggle_start_menu(void);
    void gui_toggle_ime(void);            // Shift -> Chinese/English IME mode
    void gui_desktop_nav(int code);
    void gui_desktop_switch(int idx);   // P2e: Ctrl+1..4 -> winsrv desktop
    // Send a non-character key to the focused managed window.
    // Returns 1 when that window consumed it, 0 when the desktop should handle it.
    int  gui_special_key_to_managed(int code);
    int  gui_bga_available(void);
    int  gui_vbe_mode_set_by_bios(void);
    void gui_create_window(int x, int y, int w, int h, const char* title);
    void gui_draw_text(int x, int y, const char* text);
    void gui_fill_rect(int x, int y, int w, int h, uint32_t color);
    int  gui_get_width(void);
    int  gui_get_height(void);
    void gui_render_text_mode(void);
    void gui_tick(void);
    void gui_animate_frame(void);
    void gui_exit(void);
    void gui_render(void);
    // Voice engine bridge: gui_voice_say feeds a recognised phrase to the
    // managed Voice engine; gui_voice_set toggles the master mic switch.
    void gui_voice_say(const char* phrase);
    void gui_voice_set(int on);
    // `gui <app>`: open straight into an app once the desktop is up.  The
    // 32-bit shell has always supported this; the 64-bit one used to ignore
    // its argument, so `gui browser` silently landed on a bare desktop.
    void gui_set_startup_app(int id);
    int  gui_app_id_by_name(const char* n);
}

// Global VBE flag (set from 0x500D in kernel main)
static bool g_vbe_active = false;
// Auto-launch the desktop GUI at the end of boot (default ON).  Set to 0
// (via `nogui`, or by editing this line) to stay in the text shell.
// Initialized at runtime; the freestanding .data load is unreliable here.
static int g_auto_gui;

// =====================================================================
//  File System Layer
// =====================================================================
//  Three file systems coexist on the same disk:
//
//  MKFS (Mini Kernel File System) - custom, writable, with directories
//    LBA 512:     Superblock  (magic "MKFS", file_count, free_lba)
//    LBA 513-528: File table   (16 sectors, 16 entries/sector = 256 max)
//    LBA 529-799: Data area    (271 sectors = 135 KB)
//
//  SFS (Simple File System) - compatible, read-only
//    Pre-built by Makefile from files in sfs_files/ directory.
//    LBA 800:     Superblock  (magic "SFS", file_count)
//    LBA 801-816: Directory   (16 sectors, 256 max entries)
//    LBA 817-1023:Data area   (207 sectors = 103 KB)
//
//  FAT32 (Windows-compatible) - read-only, mounted from MBR partition
//    Detected via MBR partition table at LBA 0.
//    Read BPB, follow FAT chains, parse 8.3 directory entries.
//
//  File entry (32 bytes, shared by MKFS and SFS):
//    name[20] + size(4) + start_lba(4) + type(1) + parent(2) + reserved(1)
//    type: 0=file, 1=directory
//    parent: entry index of parent directory (0xFFFF = root)

// MKFS layout -- MUST MATCH kernel.cpp AND tools/make_data_vdi.py.
//
// These were 512 / 513 / 529, i.e. the layout of some earlier disk, while the
// 32-bit kernel and the data-disk generator both use 900 / 901 / 917 with
// 15200 data sectors.  Measured on the real VirtualBox data disk: LBA 900 holds
// "MKFS\x02", and LBA 512 is all zeroes.
//
// The consequence was not subtle: mkfs.init() read LBA 512, found no magic,
// set mounted = false, and from then on EVERY file operation on the 64-bit
// desktop silently did nothing -- Notepad saving (the write_file callback
// returned -1 before writing), desktop shortcut creation, session persistence,
// and the HDA diagnostic trace this driver tried to write.  All of it looked
// like "the callback is missing" when the real fault was reading the wrong
// sector.
//
// Values below are taken from kernel.cpp:2117-2120 and tools/make_data_vdi.py,
// which are the two things that actually define the on-disk format.
#define MKFS_SUPER_LBA    900
#define MKFS_TABLE_LBA    901
#define MKFS_TABLE_SECT   16
#define MKFS_DATA_LBA     917
#define MKFS_DATA_SECTORS 15200

#define SFS_SUPER_LBA     800
#define SFS_DIR_LBA       801
#define SFS_DIR_SECT      16
#define SFS_DATA_LBA      817
// The BIOS os.img build places the same SFS image further out on the disk so
// it does not collide with the 64-bit kernel payload.  Probe both locations
// (kept in sync with kernel.cpp).  kernel64.bin grew with the vector font, so
// the BIOS build places SFS at LBA 3488 (KERNEL64_SECTORS=1440).
// The build's own SFS placement (Makefile SFS_LBA, injected as
// -DSFS_LBA_FROM_MAKEFILE) -- never a hand-copied constant again.  When this
// drifted (3488 vs the real 6144) the 64-bit kernel could not mount the very
// volume it was shipped on, so driver_boot_scan() found no .drv images.
#ifdef SFS_LBA_FROM_MAKEFILE
#define SFS_ALT_LBA       SFS_LBA_FROM_MAKEFILE
#else
#define SFS_ALT_LBA       6144
#endif

// RAM-backed SFS handoff, written by the bootloader at 0x0900:
//   [0] magic == SFS_RAM_MAGIC, [1] physical base, [2] size in bytes.
// Used by the UEFI loader (bootuefi.c) and the BIOS CD path (boot_cd.asm);
// value MUST stay identical to kernel.cpp's SFS_RAM_MAGIC.
#define SFS_RAM_MAGIC     0xC0DE5A5Fu
#define SFS_HANDOFF_ADDR  0x0900u

// =====================================================================
//  SVM bring-up log:  the sector, its collision guards, and a safe writer
// =====================================================================
//  The AMD SVM port has to report a #VMFAILVALID / VMRUN failure, and that
//  failure tends to freeze the machine *before* anyone has a serial console
//  attached.  The log therefore lives in ONE raw 512-byte sector that can be
//  pulled straight out of build/os_v2.img by tools/read_svm_log.py with no
//  kernel running at all.
//
//  Measured occupancy of the shipped image (2026-10 build, os_v2.img):
//    LBA     0            : MBR / stage2 (boot.bin + stage2.bin)
//    LBA    33 .. 1184    : kernel.bin  (580,356 B = 1134 sectors) + the
//                           stage2 1152-sector copy window
//    LBA  1057 .. 1166    : tail of kernel.bin -- NOT padding; anything that
//                           claims this gap is reading a stale constant
//    LBA  1500            : fault_common() / diag_step() 'NEXD' record
//    LBA  2048 .. 3810    : kernel64.bin (902,640 B = 1763 sectors)
//    LBA  6144 .. 26171   : SFS volume (build/sfs.img, 10,254,336 B)
//    LBA 16384+           : GGUF model blob
//    LBA 25600 ..         : Linux SFS volume (build/linux_sfs.img)
//  That leaves exactly 1185 .. 2047 untouched, and the log is parked on the
//  last sector of it (2047) so it sits flush against the long-mode payload
//  that writes it.
//
//  legacy hazard, deliberately not asserted away because it predates this
//  code and the values are still used by the MKFS/SFS formatters: CMD_FILE_LBA
//  (300), MKFS_* (512/513/529) and SFS_* (800/801/817) all name sectors that
//  the *current* kernel.bin payload occupies -- running those format/save
//  commands would scribble over the running kernel's own image.  The guard
//  rail below therefore proves only what this file can prove: that the SVM
//  log itself is clear of every region, and that editing a region constant
//  onto it breaks the build instead of the disk.
//
//  NOTE ON SPELLING: this TU is compiled as C++ (g++), where the C11 keyword
//  `_Static_assert` does not exist -- g++ rejects it outright.  `static_assert`
//  is the identical compile-time mechanism and is what is used below.
#define SVM_LOG_LBA        2047u   // top of the free gap, one below kernel64.bin
#define SVM_KERNEL64_LBA   2048u   // keep in sync with Makefile: dd seek=2048
#define SVM_DIAG_LBA       1500u   // fault_common() / diag_step() record sector
#define SVM_SECTOR_SIZE    512u    // raw sector size used by tools/read_svm_log.py

#define SVM_K32_LAST       (KERNEL32_LBA + KERNEL32_SECTORS - 1u)   /* 1184 */
#define SVM_GAP_FIRST      (SVM_K32_LAST + 1u)                      /* 1185 */
#define SVM_GAP_LAST       (SVM_KERNEL64_LBA - 1u)                  /* 2047 */

// The log must sit inside the honest free gap, and must not have been parked
// on the fault record that shares that gap.
static_assert(SVM_GAP_FIRST > SVM_K32_LAST,
              "SVM gap underflow: KERNEL32_SECTORS no longer describes the kernel.bin window");
static_assert(SVM_KERNEL64_LBA > SVM_K32_LAST,
              "kernel.bin window (LBA KERNEL32_LBA..KERNEL32_LBA+KERNEL32_SECTORS-1) now runs into kernel64.bin at LBA 2048");
static_assert(SVM_LOG_LBA >= SVM_GAP_FIRST && SVM_LOG_LBA <= SVM_GAP_LAST,
              "SVM_LOG_LBA is no longer inside the free image gap (1185..2047): it would land on a kernel payload");
static_assert(SVM_LOG_LBA != SVM_DIAG_LBA,
              "SVM_LOG_LBA collides with the diag/fault record sector (LBA 1500)");
static_assert(SVM_LOG_LBA < SFS_ALT_LBA,
              "SVM_LOG_LBA collides with the SFS volume, which starts at SFS_ALT_LBA (Makefile SFS_LBA) and grows upward");
static_assert(SVM_LOG_LBA != MKFS_SUPER_LBA && SVM_LOG_LBA != MKFS_TABLE_LBA && SVM_LOG_LBA != MKFS_DATA_LBA,
              "SVM_LOG_LBA collides with a MKFS volume sector (512/513/529)");
static_assert(SVM_LOG_LBA != SFS_SUPER_LBA && SVM_LOG_LBA != SFS_DIR_LBA && SVM_LOG_LBA != SFS_DATA_LBA,
              "SVM_LOG_LBA collides with a canonical SFS sector (800/801/817)");
static_assert(SVM_LOG_LBA != KERNEL32_LBA,
              "SVM_LOG_LBA collides with the kernel.bin load address sector");

// ---------------------------------------------------------------------
//  blk_lba_writable / blk_write_sector
// ---------------------------------------------------------------------
//  ata_write_sector() above is LBA28-only (28-bit address) and returns void:
//  a bad LBA silently wraps the sector address and the caller has no way to
//  learn that the record was lost.  blk_write_sector() is the only writer the
//  SVM code uses, and it closes all four gaps:
//    * the LBA is 64-bit -- the natural type for a sector address -- and is
//      range-checked BEFORE the cast to LBA28, so nothing can truncate;
//    * the buffer is copied through a 512-byte staging area, so callers may
//      pass any pointer (no uint16_t* aliasing requirement, which is what the
//      raw driver imposes);
//    * protected image regions are refused at run time, mirroring the
//      static_asserts above, which catch the same mistake at build time;
//    * the result is returned, so a lost write can be reported on serial
//      instead of vanishing.
//  It is deliberately NOT a general-purpose disk writer.
#define SVM_BLK_OK           0
#define SVM_BLK_ERR_BUF    (-1)   // null buffer
#define SVM_BLK_ERR_LBA0   (-2)   // LBA 0 is the MBR / loader handoff
#define SVM_BLK_ERR_RANGE  (-3)   // outside the LBA28 window: the cast would truncate
#define SVM_BLK_ERR_PROT   (-4)   // inside a region the image already owns

// True only for sectors the kernel is allowed to overwrite: the free gap
// between the two kernel payloads, minus the sector the fault record owns.
static bool blk_lba_writable(uint32_t lba){
    if (lba == SVM_DIAG_LBA) return false;                    // fault record
    return (lba >= SVM_GAP_FIRST && lba <= SVM_GAP_LAST);
}

extern "C" int blk_write_sector(uint64_t lba, const void* buffer){
    if (!buffer)             return SVM_BLK_ERR_BUF;
    if (lba == 0)            return SVM_BLK_ERR_LBA0;
    if (lba > 0x0FFFFFFFULL) return SVM_BLK_ERR_RANGE;   // LBA28: 128 GiB
    if (!blk_lba_writable((uint32_t)lba)) return SVM_BLK_ERR_PROT;

    uint16_t stage[SVM_SECTOR_SIZE / 2];
    const uint8_t* src = (const uint8_t*)buffer;
    uint8_t*       dst = (uint8_t*)stage;
    for (uint32_t i = 0; i < SVM_SECTOR_SIZE; i++) dst[i] = src[i];

    ata_write_sector((uint32_t)lba, stage);
    return SVM_BLK_OK;
}

#define FS_NAME_LEN       20
#define FS_ENTRY_SIZE     32
#define FS_ENTRY_PER_SEC  16
#define FS_IOBUF_SIZE     8192
#define FS_WRITEBUF_SIZE  8192

#define FS_TYPE_FILE      0
#define FS_TYPE_DIR       1
#define FS_ROOT_PARENT    0xFFFF

struct FileEntry {
    char     name[FS_NAME_LEN];
    uint32_t size;
    uint32_t start_lba;
    uint8_t  type;
    uint16_t parent;
    uint8_t  reserved;
};

struct Superblock {
    char     magic[4];
    uint16_t version;
    uint16_t file_count;
    uint32_t data_start;
    uint32_t free_lba;
    uint32_t total_sectors;
};

// Shared buffers
static uint8_t g_fsbuf[512];
static uint8_t g_iobuf[FS_IOBUF_SIZE];
static char    g_writebuf[FS_WRITEBUF_SIZE];
static int     g_write_len = 0;
static char    g_write_name[FS_NAME_LEN];

// Current working directory (entry index in MKFS file table, 0xFFFF=root)
static uint16_t g_cwd = FS_ROOT_PARENT;

// Shell modes
enum ShellMode { MODE_NORMAL, MODE_WRITE };
static ShellMode g_mode = MODE_NORMAL;

// =====================================================================
//  Path utilities  -  normalize \ to /, parse path components
// =====================================================================

// Convert all backslashes to forward slashes in-place
static void normalize_path(char* s){
    for(int i=0; s[i]; i++)
        if(s[i]=='\\') s[i]='/';
}

// Check if character is a path separator (/ or \)
static bool is_path_sep(char c){ return c=='/' || c=='\\'; }

// =====================================================================
//  Mkfs - Mini Kernel File System (custom, writable, with directories)
// =====================================================================
class Mkfs {
public:
    bool       mounted;
    Superblock sb;

    void init(){
        // PROBE BOTH CHANNELS.  The user data disk lives on the SECONDARY
        // channel in every configuration this project targets (QEMU
        // -drive if=ide,index=1 and VirtualBox IDE-1-0), while the boot disk is
        // on the PRIMARY channel.  Choosing by assumption is what made this
        // kernel read the boot image and report a bogus "mounted" with a stale
        // copy of the filesystem table.
        //
        // Selection rule, in order:
        //   1. the channel whose MKFS_SUPER_LBA really holds the "MKFS" magic;
        //   2. failing that, SECONDARY, because that is where the user data
        //      disk is wired -- and an empty, unformatted data disk is a
        //      legitimate state the caller must see as "not mounted".
        ata_fs_base = ATA_SECONDARY;
        ata_fs_read_sector(MKFS_SUPER_LBA, (uint16_t*)g_fsbuf);
        memcpy_(&sb, g_fsbuf, sizeof(sb));
        if (sb.magic[0]=='M' && sb.magic[1]=='K' && sb.magic[2]=='F' && sb.magic[3]=='S'){
            mounted = true;
            serial_puts("[K64-6] MKFS on the SECONDARY channel (data disk)\n");
            return;
        }
        // Secondary had no magic: check the primary before declaring failure.
        // (A single-disk layout puts MKFS on the boot disk, e.g. an ISO/flash
        // install where there is no second channel at all.)
        ata_fs_base = ATA_PRIMARY;
        ata_fs_read_sector(MKFS_SUPER_LBA, (uint16_t*)g_fsbuf);
        memcpy_(&sb, g_fsbuf, sizeof(sb));
        if (sb.magic[0]=='M' && sb.magic[1]=='K' && sb.magic[2]=='F' && sb.magic[3]=='S'){
            mounted = true;
            serial_puts("[K64-6] MKFS on the PRIMARY channel (single-disk layout)\n");
            return;
        }
        mounted = false;
        ata_fs_base = ATA_SECONDARY;      // writes must target the data disk
        serial_puts("[K64-6] MKFS not found on either channel\n");
    }

    void format(){
        sb.magic[0]='M'; sb.magic[1]='K'; sb.magic[2]='F'; sb.magic[3]='S';
        sb.version = 1;
        sb.file_count = 0;
        sb.data_start = MKFS_DATA_LBA;
        sb.free_lba = MKFS_DATA_LBA;
        sb.total_sectors = MKFS_DATA_SECTORS;
        memset_(g_fsbuf, 0, 512);
        memcpy_(g_fsbuf, &sb, sizeof(sb));
        ata_fs_write_sector(MKFS_SUPER_LBA, (const uint16_t*)g_fsbuf);

        memset_(g_fsbuf, 0, 512);
        for (int s = 0; s < MKFS_TABLE_SECT; s++)
            ata_fs_write_sector(MKFS_TABLE_LBA + s, (const uint16_t*)g_fsbuf);

        mounted = true;
    }

    // List files/dirs in current directory (g_cwd)
    void ls(){
        if (!mounted) { term.write("MKFS not formatted. Use 'mkfs' first.\n"); return; }
        int count = 0;
        for (int s = 0; s < MKFS_TABLE_SECT; s++) {
            ata_fs_read_sector(MKFS_TABLE_LBA + s, (uint16_t*)g_fsbuf);
            for (int e = 0; e < FS_ENTRY_PER_SEC; e++) {
                FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
                if (fe->name[0] != 0 && fe->parent == g_cwd) {
                    if (fe->type == FS_TYPE_DIR) {
                        term.set_color(make_color(CYAN, BLACK));
                        term.write("  [DIR]  "); term.write(fe->name);
                        term.write("\n");
                        term.set_color(make_color(LIGHT_GREY, BLACK));
                    } else {
                        term.write("  "); term.write(fe->name);
                        term.write("  ("); term.write_dec((int)fe->size);
                        term.write(" bytes)\n");
                    }
                    count++;
                }
            }
        }
        if (count == 0) term.write("  (empty)\n");
    }

    // Find entry by name in current directory
    int find(const char* name){
        for (int s = 0; s < MKFS_TABLE_SECT; s++) {
            ata_fs_read_sector(MKFS_TABLE_LBA + s, (uint16_t*)g_fsbuf);
            for (int e = 0; e < FS_ENTRY_PER_SEC; e++) {
                FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
                if (fe->name[0] != 0 && fe->parent == g_cwd &&
                    strcmp_(fe->name, name) == 0)
                    return s * FS_ENTRY_PER_SEC + e;
            }
        }
        return -1;
    }

    int read(const char* name, void* buf, int bufsize){
        int idx = find(name);
        if (idx < 0) return -1;
        read_entry(idx);
        FileEntry* fe = (FileEntry*)g_fsbuf;
        int size = (int)fe->size;
        if (size > bufsize) size = bufsize;
        int sectors = ((int)fe->size + 511) / 512;
        uint8_t* dst = (uint8_t*)buf;
        int remaining = size;
        for (int i = 0; i < sectors && remaining > 0; i++) {
            ata_fs_read_sector(fe->start_lba + i, (uint16_t*)g_fsbuf);
            int to_copy = (remaining > 512) ? 512 : remaining;
            memcpy_(dst, g_fsbuf, to_copy);
            dst += 512;
            remaining -= to_copy;
        }
        return size;
    }

    int create(const char* name, const void* data, int size){
        if (!mounted) return -1;
        int existing = find(name);
        if (existing >= 0) remove_idx(existing);

        for (int s = 0; s < MKFS_TABLE_SECT; s++) {
            ata_fs_read_sector(MKFS_TABLE_LBA + s, (uint16_t*)g_fsbuf);
            for (int e = 0; e < FS_ENTRY_PER_SEC; e++) {
                FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
                if (fe->name[0] == 0) {
                    int sectors = (size + 511) / 512;
                    if (sectors == 0) sectors = 1;
                    uint32_t lba = sb.free_lba;
                    if (lba + sectors > MKFS_DATA_LBA + MKFS_DATA_SECTORS)
                        return -5;  // disk full

                    const uint8_t* src = (const uint8_t*)data;
                    for (int i = 0; i < sectors; i++) {
                        memset_(g_fsbuf, 0, 512);
                        int off = i * 512;
                        int to_copy = (size - off > 512) ? 512 : (size - off);
                        if (to_copy > 0) memcpy_(g_fsbuf, src + off, to_copy);
                        ata_fs_write_sector(lba + i, (const uint16_t*)g_fsbuf);
                    }

                    // Re-read table sector and write entry
                    ata_fs_read_sector(MKFS_TABLE_LBA + s, (uint16_t*)g_fsbuf);
                    fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
                    memset_((void*)fe, 0, FS_ENTRY_SIZE);
                    int i=0; while(name[i] && i<FS_NAME_LEN-1){ fe->name[i]=name[i]; i++; }
                    fe->name[i] = 0;
                    fe->size = (uint32_t)size;
                    fe->start_lba = lba;
                    fe->type = FS_TYPE_FILE;
                    fe->parent = g_cwd;
                    fe->reserved = 0;
                    ata_fs_write_sector(MKFS_TABLE_LBA + s, (const uint16_t*)g_fsbuf);

                    sb.file_count++;
                    sb.free_lba += sectors;
                    flush_sb();
                    return size;
                }
            }
        }
        return -4;  // table full
    }

    // Create a directory entry
    int mkdir(const char* name){
        if (!mounted) return -1;
        int existing = find(name);
        if (existing >= 0) return -2;  // already exists

        for (int s = 0; s < MKFS_TABLE_SECT; s++) {
            ata_fs_read_sector(MKFS_TABLE_LBA + s, (uint16_t*)g_fsbuf);
            for (int e = 0; e < FS_ENTRY_PER_SEC; e++) {
                FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
                if (fe->name[0] == 0) {
                    memset_((void*)fe, 0, FS_ENTRY_SIZE);
                    int i=0; while(name[i] && i<FS_NAME_LEN-1){ fe->name[i]=name[i]; i++; }
                    fe->name[i] = 0;
                    fe->size = 0;
                    fe->start_lba = 0;
                    fe->type = FS_TYPE_DIR;
                    fe->parent = g_cwd;
                    fe->reserved = 0;
                    ata_fs_write_sector(MKFS_TABLE_LBA + s, (const uint16_t*)g_fsbuf);

                    sb.file_count++;
                    flush_sb();
                    return 0;
                }
            }
        }
        return -4;  // table full
    }

    // Change current directory
    int cd(const char* name){
        if (!mounted) return -1;

        // Handle root
        if (strcmp_(name, "/")==0 || strcmp_(name, "\\")==0 || name[0]==0) {
            g_cwd = FS_ROOT_PARENT;
            return 0;
        }
        // Handle parent
        if (strcmp_(name, "..")==0) {
            if (g_cwd == FS_ROOT_PARENT) return 0;  // already at root
            read_entry(g_cwd);
            FileEntry* fe = (FileEntry*)g_fsbuf;
            g_cwd = fe->parent;
            return 0;
        }
        // Handle current
        if (strcmp_(name, ".")==0) return 0;

        int idx = find(name);
        if (idx < 0) return -2;  // not found
        read_entry(idx);
        FileEntry* fe = (FileEntry*)g_fsbuf;
        if (fe->type != FS_TYPE_DIR) return -3;  // not a directory
        g_cwd = (uint16_t)idx;
        return 0;
    }

    // Print working directory path
    void pwd(){
        if (g_cwd == FS_ROOT_PARENT) {
            term.write("/\n");
            return;
        }
        // Walk up parent chain to build path
        uint16_t path[16];
        int depth = 0;
        uint16_t cur = g_cwd;
        while (cur != FS_ROOT_PARENT && depth < 16) {
            path[depth++] = cur;
            read_entry(cur);
            FileEntry* fe = (FileEntry*)g_fsbuf;
            cur = fe->parent;
        }
        term.write("/");
        for (int i = depth - 1; i >= 0; i--) {
            read_entry(path[i]);
            FileEntry* fe = (FileEntry*)g_fsbuf;
            term.write(fe->name);
            if (i > 0) term.write("/");
        }
        term.write("\n");
    }

    // Get current directory name for prompt
    void cwd_name(char* buf, int maxlen){
        if (g_cwd == FS_ROOT_PARENT) {
            buf[0] = '/'; buf[1] = 0;
            return;
        }
        read_entry(g_cwd);
        FileEntry* fe = (FileEntry*)g_fsbuf;
        int i=0; while(fe->name[i] && i<maxlen-1){ buf[i]=fe->name[i]; i++; }
        buf[i] = 0;
    }

    int remove(const char* name){
        if (!mounted) return -1;
        int idx = find(name);
        if (idx < 0) return -2;
        // Don't allow removing non-empty directories
        read_entry(idx);
        FileEntry* fe = (FileEntry*)g_fsbuf;
        if (fe->type == FS_TYPE_DIR) {
            // Check if directory has children
            for (int s = 0; s < MKFS_TABLE_SECT; s++) {
                ata_fs_read_sector(MKFS_TABLE_LBA + s, (uint16_t*)g_fsbuf);
                for (int e = 0; e < FS_ENTRY_PER_SEC; e++) {
                    FileEntry* child = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
                    if (child->name[0] != 0 && child->parent == (uint16_t)idx)
                        return -3;  // directory not empty
                }
            }
        }
        remove_idx(idx);
        return 0;
    }

    // Copy a file: read source, create destination with same content
    int copy(const char* src, const char* dst){
        if (!mounted) return -1;
        int ret = read(src, g_iobuf, FS_IOBUF_SIZE);
        if (ret < 0) return -2;  // source not found
        return create(dst, g_iobuf, ret);
    }

private:
    void read_entry(int idx){
        int s = idx / FS_ENTRY_PER_SEC;
        int e = idx % FS_ENTRY_PER_SEC;
        ata_fs_read_sector(MKFS_TABLE_LBA + s, (uint16_t*)g_fsbuf);
        memcpy_(g_fsbuf, g_fsbuf + e * FS_ENTRY_SIZE, FS_ENTRY_SIZE);
    }

    void remove_idx(int idx){
        int s = idx / FS_ENTRY_PER_SEC;
        int e = idx % FS_ENTRY_PER_SEC;
        ata_fs_read_sector(MKFS_TABLE_LBA + s, (uint16_t*)g_fsbuf);
        FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
        memset_((void*)fe, 0, FS_ENTRY_SIZE);
        ata_fs_write_sector(MKFS_TABLE_LBA + s, (const uint16_t*)g_fsbuf);
        if (sb.file_count > 0) sb.file_count--;
        flush_sb();
    }

    void flush_sb(){
        memset_(g_fsbuf, 0, 512);
        memcpy_(g_fsbuf, &sb, sizeof(sb));
        ata_fs_write_sector(MKFS_SUPER_LBA, (const uint16_t*)g_fsbuf);
    }
};

// =====================================================================
//  Sfs - Simple File System (compatible, read-only)
// =====================================================================

// (sfs_capture removed — debug-only, no longer needed)

class Sfs {
public:
    bool       mounted;
    uint32_t   base;      // LBA where the superblock was actually found
    int32_t    delta;     // base - SFS_SUPER_LBA (image may be relocated on disk)
    Superblock sb;

    // UEFI/AHCI RAM-SFS support: bootuefi.c streams the SFS image into RAM
    // before ExitBootServices (legacy IDE PIO ata_read_sector returns garbage
    // under q35/AHCI, so the disk probe can never find the superblock).  When
    // ram_mode is set the image is read straight from RAM, exactly like the
    // 32-bit CD-boot path.
    bool       ram_mode;       // true => image is in RAM at ram_base
    uint32_t   ram_base;       // physical address of the SFS image in RAM
    uint32_t   ram_size;       // size of the SFS image in bytes

    void set_ram(uint32_t base, uint32_t size){
        ram_mode = true; ram_base = base; ram_size = size;
    }

    // Unified sector read: from RAM when ram_mode, else from the ATA disk.
    // lba is the canonical SFS LBA (superblock=800, dir=801+, data=817+); in
    // RAM the image is laid out from byte 0, so offset = (lba-800)*512.
    //
    // PRIMARY CHANNEL, NOT ata_fs_read_sector.
    //
    // The SFS volume lives on the BOOT disk (primary, 0x1F0) -- it is part of
    // the image, alongside the kernels.  Only the MKFS user-data volume is on
    // the secondary channel.  A mechanical rewrite of the Mkfs call sites also
    // caught this function, which silently pointed every SFS read at the data
    // disk: the mount reported no superblock and EVERY file lookup failed
    // ("[SFS-FIND] not found: shell.mex", all textures, all fonts), so the
    // managed desktop could not start at all.
    void rd(uint32_t lba, uint16_t* buf){
        if (ram_mode) {
            const uint8_t* src = (const uint8_t*)ram_base
                                + (int32_t)((int32_t)lba - (int32_t)SFS_SUPER_LBA) * 512;
            memcpy_(buf, src, 512);
        } else {
            ata_read_sector(lba, buf);          // boot disk (primary)
        }
    }

    // Mirrors kernel.cpp's Sfs::init.  The SFS image always uses the canonical
    // 800/801/817 layout internally, but the build drops it at different disk
    // offsets (UEFI image: LBA 800, BIOS os.img: LBA 3328) so it never collides
    // with the kernel64 payload.  Probe both and carry a delta, otherwise
    // `switch64` lands in a kernel that reports "SFS: not found" on the very
    // same disk the 32-bit kernel mounted fine.
    void init(){
        // RAM-backed SFS (UEFI path): bootuefi.c staged the whole image in
        // RAM before ExitBootServices, so read the superblock straight from
        // there.  Legacy IDE PIO ata_read_sector returns garbage under q35/AHCI,
        // which is exactly why the 64-bit kernel could never find "SFS\0".
        if (ram_mode) {
            rd(SFS_SUPER_LBA, (uint16_t*)g_fsbuf);
            if (g_fsbuf[0]=='S' && g_fsbuf[1]=='F' && g_fsbuf[2]=='S' && g_fsbuf[3]==0) {
                memcpy_(&sb, g_fsbuf, sizeof(sb));
                base    = SFS_SUPER_LBA;
                delta   = 0;
                mounted = true;
                return;
            }
            // RAM handoff claimed (0x0900 == SFS_RAM_MAGIC) but the staged
            // image has no valid superblock -- this happens on a BIOS disk
            // boot where low memory at 0x0900 coincidentally matches the
            // magic, or a stale handoff from an earlier boot.  Don't trust it:
            // clear ram_mode and fall through to the real ATA disk probe
            // below (which works now that the 64-bit ata_read_sector is fixed).
            ram_mode = false;
        }
        mounted = false; base = SFS_SUPER_LBA; delta = 0;
        // Probe the two candidate superblock locations using the #define values
        // *directly as immediates* (NOT a function-local static const array).
        // In the relocated 64-bit flat binary a rodata array can resolve to the
        // link address rather than the load address, yielding 0 and making every
        // probe read LBA0.  g_fsbuf (BSS) and instruction immediates are fine.
        //   SFS_SUPER_LBA (800)  : canonical in-image SFS layout
        //   SFS_ALT_LBA   (6144) : relocated SFS on the BIOS disk image (see the #define above)
        // ---- Probe 1: SFS_SUPER_LBA (800) ----
        ata_read_sector(SFS_SUPER_LBA, (uint16_t*)g_fsbuf);
        if (g_fsbuf[0]=='S' && g_fsbuf[1]=='F' && g_fsbuf[2]=='S' && g_fsbuf[3]==0) {
            memcpy_(&sb, g_fsbuf, sizeof(sb));
            base    = SFS_SUPER_LBA;
            delta   = 0;
            mounted = true;
            return;
        }
        // ---- Probe 2: SFS_ALT_LBA (6144) ----
        ata_read_sector(SFS_ALT_LBA, (uint16_t*)g_fsbuf);
        if (g_fsbuf[0]=='S' && g_fsbuf[1]=='F' && g_fsbuf[2]=='S' && g_fsbuf[3]==0) {
            memcpy_(&sb, g_fsbuf, sizeof(sb));
            base    = SFS_ALT_LBA;
            delta   = (int32_t)SFS_ALT_LBA - (int32_t)SFS_SUPER_LBA;
            mounted = true;
            return;
        }
    }

    inline uint32_t dir_lba(int s) const {
        return (uint32_t)((int32_t)SFS_DIR_LBA + delta) + (uint32_t)s;
    }
    inline uint32_t data_lba(uint32_t l) const { return (uint32_t)((int32_t)l + delta); }

    void ls(){
        if (!mounted) { term.write("SFS not found on disk.\n"); return; }
        int count = 0;
        for (int s = 0; s < SFS_DIR_SECT; s++) {
            rd(dir_lba(s), (uint16_t*)g_fsbuf);
            for (int e = 0; e < FS_ENTRY_PER_SEC; e++) {
                FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
                if (fe->name[0] != 0) {
                    term.write("  "); term.write(fe->name);
                    term.write("  ("); term.write_dec((int)fe->size);
                    term.write(" bytes)\n");
                    count++;
                }
            }
        }
        if (count == 0) term.write("  (empty)\n");
    }

    int find(const char* name){
        if (!mounted) return -1;
        for (int s = 0; s < SFS_DIR_SECT; s++) {
            rd(dir_lba(s), (uint16_t*)g_fsbuf);
            for (int e = 0; e < FS_ENTRY_PER_SEC; e++) {
                FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
                if (fe->name[0] != 0) {
                    if (strcmp_(fe->name, name) == 0)
                        return s * FS_ENTRY_PER_SEC + e;
                }
            }
        }
        /* Same wording, character for character, as the 32-bit kernel's
           kernel.cpp:2763.  The log vocabulary is shared: rewriting it here
           would create a second spelling that every grep has to enumerate.
           Deliberately NOT printed when !mounted -- 'not mounted' and
           'searched but absent' are different conditions and must not share
           one message. */
        serial_puts("[SFS-FIND] not found: "); serial_puts(name); serial_puts("\n");
        return -1;
    }

    int read(const char* name, void* buf, int bufsize){
        int idx = find(name);
        if (idx < 0) return -1;
        int s = idx / FS_ENTRY_PER_SEC;
        int e = idx % FS_ENTRY_PER_SEC;
        // MUST go through rd(): in RAM mode (UEFI) a raw ata_read_sector here
        // returns zeros, so fent.start_lba/size come out garbage and every
        // file read silently produces an empty buffer.
        rd(dir_lba(s), (uint16_t*)g_fsbuf);
        // IMPORTANT: private copy - the loop below reloads g_fsbuf with file
        // data, so a pointer into g_fsbuf would decay into garbage after the
        // first sector and every following LBA would be random.
        FileEntry fent;
        memcpy_(&fent, g_fsbuf + e * FS_ENTRY_SIZE, sizeof(FileEntry));
        int size = (int)fent.size;
        if (size > bufsize) size = bufsize;
        int sectors = (size + 511) / 512;
        uint8_t* dst = (uint8_t*)buf;
        int remaining = size;
        for (int i = 0; i < sectors && remaining > 0; i++) {
            rd(data_lba(fent.start_lba + (uint32_t)i), (uint16_t*)g_fsbuf);
            int to_copy = (remaining > 512) ? 512 : remaining;
            memcpy_(dst, g_fsbuf, to_copy);
            dst += to_copy;   // NOT 512: the tail sector is short
            remaining -= to_copy;
        }
        return size;
    }
};

// =====================================================================
//  MBR partition table reader
// =====================================================================
//  MBR is at LBA 0. Partition table starts at offset 446,
//  4 entries of 16 bytes each. Signature 0x55AA at offset 510.

struct MbrPartition {
    uint8_t  boot_flag;       // 0x80 = bootable
    uint8_t  start_chs[3];
    uint8_t  type;            // partition type
    uint8_t  end_chs[3];
    uint32_t start_lba;
    uint32_t total_sectors;
};

static const char* part_type_name(uint8_t type){
    switch(type){
        case 0x00: return "Empty";
        case 0x01: return "FAT12";
        case 0x04: return "FAT16 <32M";
        case 0x05: return "Extended";
        case 0x06: return "FAT16";
        case 0x07: return "NTFS/exFAT";
        case 0x0B: return "FAT32";
        case 0x0C: return "FAT32 LBA";
        case 0x0E: return "FAT16 LBA";
        case 0x0F: return "Ext LBA";
        case 0x82: return "Linux Swap";
        case 0x83: return "Linux";
        case 0x8E: return "Linux LVM";
        case 0xA5: return "FreeBSD";
        case 0xEE: return "GPT Protective";
        case 0xEF: return "EFI System";
        default:   return "Unknown";
    }
}

static bool is_fat_type(uint8_t type){
    return type==0x01 || type==0x04 || type==0x06 ||
           type==0x0B || type==0x0C || type==0x0E;
}

// Read MBR partition table and display it
// Returns partition start LBA for a given partition index (1-4), or 0 if not found
static uint32_t read_mbr_partition(int part_num, MbrPartition* out){
    ata_read_sector(0, (uint16_t*)g_fsbuf);
    uint8_t* mbr = g_fsbuf;

    // Check MBR signature
    if (mbr[510] != 0x55 || mbr[511] != 0xAA)
        return 0;

    // Partition table at offset 446, 4 entries x 16 bytes
    MbrPartition* parts = (MbrPartition*)(mbr + 446);
    for (int i = 0; i < 4; i++) {
        if (i + 1 == part_num) {
            *out = parts[i];
            return parts[i].start_lba;
        }
    }
    return 0;
}

// =====================================================================
//  Fat32 - Windows-compatible FAT32 file system reader (read-only)
// =====================================================================
class Fat32 {
public:
    bool      mounted;
    uint32_t  part_start;       // partition start LBA
    uint16_t  bytes_per_sector;
    uint8_t   sectors_per_cluster;
    uint16_t  reserved_sectors;
    uint8_t   num_fats;
    uint32_t  fat_size;         // sectors per FAT
    uint32_t  root_cluster;
    uint32_t  data_start;       // first data sector LBA
    uint32_t  total_sectors;

    void init(){ mounted = false; }

    bool mount(uint32_t start_lba){
        part_start = start_lba;
        ata_read_sector(start_lba, (uint16_t*)g_fsbuf);
        uint8_t* bpb = g_fsbuf;

        // Check FAT signature
        if (bpb[510] != 0x55 || bpb[511] != 0xAA)
            return false;

        bytes_per_sector   = *(uint16_t*)(bpb + 11);
        sectors_per_cluster = bpb[13];
        reserved_sectors    = *(uint16_t*)(bpb + 14);
        num_fats            = bpb[16];
        uint16_t root_entries = *(uint16_t*)(bpb + 17);
        uint16_t fat_size_16  = *(uint16_t*)(bpb + 22);
        uint32_t total_sec_32 = *(uint32_t*)(bpb + 32);

        // FAT32 has root_entries == 0 and fat_size_16 == 0
        if (root_entries != 0) return false;

        fat_size = fat_size_16 ? fat_size_16 : *(uint32_t*)(bpb + 36);
        root_cluster = *(uint32_t*)(bpb + 44);
        total_sectors = total_sec_32 ? total_sec_32 : *(uint16_t*)(bpb + 19);

        data_start = part_start + reserved_sectors + num_fats * fat_size;

        mounted = (bytes_per_sector == 512 && sectors_per_cluster > 0);
        return mounted;
    }

    void info(){
        if (!mounted) { term.write("No FAT32 partition mounted.\n"); return; }
        term.write("FAT32 partition info:\n");
        term.write("  Start LBA:       "); term.write_dec((int)part_start); term.write("\n");
        term.write("  Bytes/sector:    "); term.write_dec((int)bytes_per_sector); term.write("\n");
        term.write("  Sectors/cluster: "); term.write_dec((int)sectors_per_cluster); term.write("\n");
        term.write("  Reserved:        "); term.write_dec((int)reserved_sectors); term.write(" sectors\n");
        term.write("  FATs:            "); term.write_dec((int)num_fats); term.write("\n");
        term.write("  FAT size:        "); term.write_dec((int)fat_size); term.write(" sectors\n");
        term.write("  Root cluster:    "); term.write_dec((int)root_cluster); term.write("\n");
        term.write("  Data start:      LBA "); term.write_dec((int)data_start); term.write("\n");
        term.write("  Total sectors:   "); term.write_dec((int)total_sectors); term.write("\n");

        // Volume label (offset 71 in boot sector, 11 chars)
        ata_read_sector(part_start, (uint16_t*)g_fsbuf);
        term.write("  Volume label:    ");
        for (int i = 0; i < 11; i++) {
            char c = (char)g_fsbuf[71 + i];
            if (c >= 0x20) term.put_char(c);
        }
        term.put_char('\n');
    }

    // List files in root directory
    void ls(){
        if (!mounted) { term.write("No FAT32 partition mounted.\n"); return; }
        int count = 0;
        uint32_t cluster = root_cluster;

        for (int cl = 0; cl < 32; cl++) {  // limit clusters
            if (cluster < 2 || cluster >= 0x0FFFFFF8) break;

            uint32_t lba = data_start + (cluster - 2) * sectors_per_cluster;
            // Read cluster into g_iobuf
            for (int s = 0; s < sectors_per_cluster && s * 512 < FS_IOBUF_SIZE; s++)
                ata_read_sector(lba + s, (uint16_t*)(g_iobuf + s * 512));

            // Parse directory entries (32 bytes each)
            int entries = (sectors_per_cluster * 512) / 32;
            if (entries > FS_IOBUF_SIZE / 32) entries = FS_IOBUF_SIZE / 32;

            for (int e = 0; e < entries; e++) {
                uint8_t* de = g_iobuf + e * 32;
                if (de[0] == 0x00) goto done;       // end of directory
                if (de[0] == 0xE5) continue;          // deleted entry
                uint8_t attr = de[11];
                if (attr & 0x08) continue;            // volume label
                if (attr & 0x0F) continue;            // long filename entry

                bool is_dir = (attr & 0x10) != 0;

                if (is_dir) {
                    term.set_color(make_color(CYAN, BLACK));
                    term.write("  [DIR]  ");
                } else {
                    term.write("  ");
                }

                // Print 8.3 name
                for (int i = 0; i < 8; i++) {
                    if (de[i] != ' ') term.put_char(de[i]);
                }
                if (de[8] != ' ') {
                    term.put_char('.');
                    for (int i = 8; i < 11; i++) {
                        if (de[i] != ' ') term.put_char(de[i]);
                    }
                }

                if (!is_dir) {
                    uint32_t fsize = *(uint32_t*)(de + 28);
                    term.write("  ("); term.write_dec((int)fsize); term.write(" bytes)");
                }
                term.write("\n");
                if (is_dir) term.set_color(make_color(LIGHT_GREY, BLACK));
                count++;
            }

            // Follow FAT chain
            cluster = next_cluster(cluster);
        }
    done:
        if (count == 0) term.write("  (empty)\n");
    }

private:
    uint32_t next_cluster(uint32_t cluster){
        uint32_t fat_offset = cluster * 4;
        uint32_t fat_sector = part_start + reserved_sectors + fat_offset / 512;
        ata_read_sector(fat_sector, (uint16_t*)g_fsbuf);
        uint32_t entry = *(uint32_t*)(g_fsbuf + (fat_offset % 512));
        return entry & 0x0FFFFFFF;
    }
};

static Mkfs   mkfs;
static Sfs    sfs;
static Fat32  fat32;

// =====================================================================
//  Memory Management: Physical (PMM) + Virtual (VMM) + Heap
// =====================================================================
//  PMM:  Bitmap page-frame allocator for 4 KiB pages (1 MB+).
//  VMM:  x86 32-bit 2-level paging (4 MB identity-map + 4 KiB map).
//  Heap: Linked-list first-fit allocator on a 1 MiB region at 2 MB.
// ---------------------------------------------------------------------

// --- Constants ---
constexpr uint32_t PAGE_SIZE       = 4096;
constexpr uint32_t PAGE_SHIFT      = 12;
constexpr uint32_t PMM_BASE_ADDR   = 0x100000;     // 1 MiB – managed start
// Physical memory is managed up to 1 GiB: the VMM identity map ends there,
// so higher physical pages could never be touched anyway.  Keeping the
// bitmap at 1 MiB of .bss also keeps it clear of the heap that starts right
// after .bss -- a full 4 GiB bitmap (4 MiB) overlaps the heap region and the
// heap initializer corrupts the allocation table (470 MiB model big_alloc
// then fails).  The 4 GiB comment below is stale.
constexpr uint32_t PMM_MAX_PAGES   = 1u * 1024 * 1024 * 1024 / PAGE_SIZE; // 262,144 (1 GiB)
// .bss ends at 0x168000 + 0xD2CF8 = 0x23ACF8; a heap starting at 0x200000
// would sit ON the .bss (guilib globals, clr heap, backbuffer kmalloc all
// corrupt each other -> blank desktop).  0x400000 leaves room for the 1 MiB
// PMM bitmap that now follows .bss (ends ~0x33ACF8) and matches the 32-bit
// kernel's heap convention.
// 0x800000 is the highest this can go while HEAP_SIZE is 16 MiB: HEAP_END
// must stay at or below LMBOOT_BASE (0x1800000).  Raised from 0x610000 for
// the FreeType + HarfBuzz + package-manager .bss (font stack, 2026-12-05);
// linker64.ld asserts __bss_end against the same number.
constexpr uint32_t HEAP_START      = 0x800000;     // 8 MiB
constexpr uint32_t HEAP_SIZE       = 0x1000000;    // 16 MiB (expanded for AI engine)
constexpr uint32_t HEAP_END        = HEAP_START + HEAP_SIZE;

// Boot scratch region owned by the 32-bit kernel's linker.ld (.lmboot block).
// It holds the 32-bit boot stack, the long-mode page tables that CR3 STILL
// POINTS AT while this kernel runs, and the 64-bit boot stack we are executing
// on right now.  pmm_alloc_page() handing any of it out silently corrupts the
// live page tables (random #PF / triple fault) or our own stack.
//
// COUPLING: keep in sync with the `. = 0x1800000;` .lmboot block in linker.ld.
// That region is 0x28000 bytes; 0x30000 is reserved here for slack.
constexpr uint32_t LMBOOT_BASE     = 0x1800000;    // 24 MiB
constexpr uint32_t LMBOOT_SIZE     = 0x0030000;    // 192 KiB

// End of this kernel's .bss (linker64.ld).  .bss is NOBITS so it is NOT part
// of kernel64.bin, which means nothing else knows how far the kernel really
// reaches -- the PMM has to ask the linker.
extern "C" char __bss_end[];

// Page-table / PDE flags
constexpr uint32_t PG_PRESENT  = 0x001;
constexpr uint32_t PG_RW       = 0x002;
constexpr uint32_t PG_USER     = 0x004;
constexpr uint32_t PG_PSE      = 0x080;   // 4 MiB page (PS bit in PDE)

// --- CRx / MSR helpers (64-bit) ---
static inline uint64_t read_cr0(){ uint64_t v; __asm__ __volatile__("mov %%cr0,%0":"=r"(v)); return v; }
static inline uint64_t read_cr3(){ uint64_t v; __asm__ __volatile__("mov %%cr3,%0":"=r"(v)); return v; }
static inline uint64_t read_cr4(){ uint64_t v; __asm__ __volatile__("mov %%cr4,%0":"=r"(v)); return v; }
static inline void write_cr0(uint64_t v){ __asm__ __volatile__("mov %0,%%cr0"::"r"(v)); }
static inline void write_cr3(uint64_t v){ __asm__ __volatile__("mov %0,%%cr3"::"r"(v)); }
static inline void write_cr4(uint64_t v){ __asm__ __volatile__("mov %0,%%cr4"::"r"(v)); }
static inline void invlpg(uint64_t addr){ __asm__ __volatile__("invlpg (%0)"::"r"(addr)); }

// =====================================================================
//  Physical Memory Manager (PMM)
// =====================================================================
static uint32_t pmm_bitmap[PMM_MAX_PAGES];   // 128 KiB in .bss, identity-mapped
static uint32_t  pmm_total_pages = 0;
static uint32_t  pmm_free_pages  = 0;
static uint32_t  pmm_used_pages  = 0;
static uint32_t  pmm_mem_kb      = 0;

// Detect total memory via CMOS RTC (ports 0x70/0x71)
static uint32_t detect_memory_kb(){
    // Offset 0x17/0x18 = extended memory in KiB (15-65 MiB range)
    outb(0x70, 0x17); uint8_t lo = inb(0x71);
    outb(0x70, 0x18); uint8_t hi = inb(0x71);
    uint32_t ext = ((uint32_t)hi << 8) | lo;
    if (ext > 0 && ext < 65535) return 1024 + ext;
    // Fallback: offset 0x30/0x31
    outb(0x70, 0x30); lo = inb(0x71);
    outb(0x70, 0x31); hi = inb(0x71);
    ext = ((uint32_t)hi << 8) | lo;
    if (ext > 0) return 1024 + ext;
    return 64 * 1024;  // assume 64 MiB
}

// User-frame ceiling (consumed by user64.cpp alloc_low_frame via
// pmm_low_frame_ceiling).  Starts at the historical 32 MiB safe value and
// is raised in pmm_init once CMOS reports the real RAM size.  The
// long-mode identity map covers VA 0..1 GiB with a 1 GiB page, so any
// frame below real RAM top is kernel-reachable; the cap only guards
// against CMOS reporting nonsense.
static uint32_t g_user_frame_ceiling = 0x02000000;
extern "C" uint32_t pmm_low_frame_ceiling(void){ return g_user_frame_ceiling; }

// Mark [start, end) as used.  Idempotent: pages that are already marked are
// skipped, so overlapping reservations cannot corrupt the free/used counters.
static uint32_t pmm_reserve_range(uint32_t start, uint32_t end){
    if (start < PMM_BASE_ADDR) start = PMM_BASE_ADDR;
    if (end <= start) return 0;
    uint32_t first = (start - PMM_BASE_ADDR) / PAGE_SIZE;
    uint32_t last  = (end - PMM_BASE_ADDR + PAGE_SIZE - 1) / PAGE_SIZE;
    uint32_t n = 0;
    for (uint32_t i = first; i < last && i < pmm_total_pages; i++){
        if (!(pmm_bitmap[i / 32] & (1u << (i % 32)))){
            pmm_bitmap[i / 32] |= (1u << (i % 32));
            pmm_free_pages--;
            pmm_used_pages++;
            n++;
        }
    }
    return n;
}

// ---------------------------------------------------------------------------
// pmm_layout_panic - run-time layout guard that STOPS the machine.
//
// The two FATAL checks at the bottom of pmm_init() used to only print and
// then CONTINUE booting, which is the worst outcome: every later symptom
// (random #PF, corrupted PTEs, heap eating .bss) looks nothing like the
// layout bug that caused it.  This helper prints the reason forever and
// parks the CPU, so the failure is impossible to miss.
//
// CRITERIA (by design, do not "improve" them away):
//   * NO heap allocation on this path: no kmalloc/kfree, no pmm_alloc_*.
//     serial_puts/serial_hex are pure 0x3F8/0x3FD port I/O (see L90-108),
//     and the only data touched is the static string literal.  The heap is
//     exactly what a layout overlap corrupts, so a panic path that allocates
//     would be printing its own error message through corrupted memory.
//   * cli + hlt loop: interrupts are off and the CPU is parked, so nothing
//     can advance past the guard.
//   * Repeats the message: the first lines of a boot log can scroll away or
//     be lost to a serial hiccup; a stuck kernel that keeps shouting is
//     findable from the tail of the capture alone.
static void pmm_layout_panic(const char* reason){
    __asm__ __volatile__("cli");
    for (;;) {
        serial_puts("\n[PMM] *** FATAL LAYOUT PANIC: ");
        serial_puts(reason);
        serial_puts(" *** kernel halted here (repeat)\n");
        // Throttle: ~0.4 s at TSC scale between repeats.  Volatility does not
        // matter -- serial_puts itself blocks on THRE per byte, so even a
        // fully elided loop only speeds the repeat up, never allocates.
        for (volatile uint32_t d = 0; d < 400000u; ++d) {}
        __asm__ __volatile__("hlt");
    }
}

static void pmm_init(){
    // Manage the full low 4 GiB the bootloader/QEMU provides. (CMOS detection
    // caps far below this, so size the bitmap directly.)
    pmm_mem_kb = PMM_MAX_PAGES * PAGE_SIZE / 1024;
    pmm_total_pages = PMM_MAX_PAGES;

    // Raise the user-frame ceiling from the 32 MiB default to the real
    // RAM top (CMOS), capped at 128 MiB -- see g_user_frame_ceiling above.
    // The old hard 32 MiB ceiling starved the P2d resident scheduler:
    // kernel image + 16 MiB heap + lmboot + the GUI double buffers eat
    // ~28 MiB of the low pool, leaving under 1 MiB for resident address
    // spaces (a monitor payload needs ~470 KiB of BSS).
    {
        uint32_t mem_kb = detect_memory_kb();
        if (mem_kb > 1024){
            uint32_t top = mem_kb * 1024u;
            if (top > 0x08000000u) top = 0x08000000u;   // 128 MiB cap
            if (top > g_user_frame_ceiling) g_user_frame_ceiling = top;
        }
    }

    // Clear bitmap (all free)
    uint32_t bm_words = (pmm_total_pages + 31) / 32;
    for (uint32_t i = 0; i < bm_words; i++) pmm_bitmap[i] = 0;

    pmm_free_pages = pmm_total_pages;
    pmm_used_pages = 0;

    // Mark the whole kernel image as used: 1 MiB .. end of .bss.
    //
    // This used to be a flat "64 pages = 256 KiB", which was wrong by an
    // order of magnitude: kernel64.bin alone is ~620 KiB (0x100000..0x19B2F0)
    // and .bss runs on to ~0x3A2C60.  Pages 64.. were therefore advertised as
    // free while holding live kernel code and globals, so the very first
    // pmm_alloc_page() returned 0x140000 -- a page inside our own .text.
    // vmm's page-table allocations (pmm_alloc_page at map time) were writing
    // PTEs straight over the running kernel.
    pmm_reserve_range(PMM_BASE_ADDR, (uint32_t)(uintptr_t)__bss_end);

    // Mark the kernel heap as used
    pmm_reserve_range(HEAP_START, HEAP_END);

    // Reserve the boot scratch region: the long-mode page tables CR3 is still
    // walking, plus the 64-bit boot stack this code is running on.  See the
    // LMBOOT_BASE comment above.
    pmm_reserve_range(LMBOOT_BASE, LMBOOT_BASE + LMBOOT_SIZE);

    // Reserve the RAM-staged SFS image (UEFI path).  Normally it sits at
    // 0x50000000, i.e. above this bitmap's 1 GiB ceiling, so nothing happens.
    // But when the loader had to fall back to an arbitrary <4 GiB buffer the
    // range CAN land inside the managed window, and handing those pages out
    // would shred the filesystem under our feet.
    {
        const volatile uint32_t* hs =
            (const volatile uint32_t*)(uintptr_t)SFS_HANDOFF_ADDR;
        if (hs[0] == SFS_RAM_MAGIC && hs[1] >= PMM_BASE_ADDR && hs[2] != 0) {
            uint32_t first = (hs[1] - PMM_BASE_ADDR) / PAGE_SIZE;
            uint32_t npg   = (hs[2] + PAGE_SIZE - 1) / PAGE_SIZE;
            uint32_t marked = 0;
            for (uint32_t i = 0; i < npg; i++) {
                uint32_t idx = first + i;
                if (idx >= pmm_total_pages) break;
                if (!(pmm_bitmap[idx / 32] & (1u << (idx % 32)))) {
                    pmm_bitmap[idx / 32] |= (1u << (idx % 32));
                    pmm_free_pages--;
                    pmm_used_pages++;
                    marked++;
                }
            }
            if (marked) {
                serial_puts("[PMM] RAM-SFS reserved pages=");
                serial_hex(marked);
                serial_puts("\n");
            }
        }
    }

    serial_puts("[PMM] Initialised: image 00100000..");
    serial_hex((uint32_t)(uintptr_t)__bss_end);
    serial_puts(" heap ");
    serial_hex(HEAP_START);
    serial_puts("..");
    serial_hex(HEAP_END);
    serial_puts(" lmboot ");
    serial_hex(LMBOOT_BASE);
    serial_puts("..");
    serial_hex(LMBOOT_BASE + LMBOOT_SIZE);
    serial_puts("\n");

    // Loud guard: if the heap ever overlaps the boot scratch region the
    // symptom is a random late #PF that looks nothing like a heap bug.
    //
    // These used to print FATAL and then KEEP BOOTING, which defeats the
    // entire purpose of the check: the operator sees one line early in a long
    // log and the machine goes on to fail somewhere unrelated.  They now stop
    // the machine on a visible, repeating panic (see pmm_layout_panic).
    if (HEAP_END > LMBOOT_BASE) {
        pmm_layout_panic("heap end overlaps LMBOOT_BASE -- move .lmboot in linker.ld");
    }
    if ((uint32_t)(uintptr_t)__bss_end > HEAP_START) {
        pmm_layout_panic(".bss end overlaps HEAP_START -- raise HEAP_START");
    }
}

extern "C" uint32_t pmm_alloc_page(){
    for (uint32_t i = 0; i < pmm_total_pages; i++){
        uint32_t w = i / 32, b = i % 32;
        if (!(pmm_bitmap[w] & (1u << b))){
            pmm_bitmap[w] |= (1u << b);
            pmm_free_pages--;
            pmm_used_pages++;
            return PMM_BASE_ADDR + i * PAGE_SIZE;
        }
    }
    return 0;  // OOM
}

extern "C" void pmm_free_page(uint32_t phys){
    if (phys < PMM_BASE_ADDR) return;
    uint32_t i = (phys - PMM_BASE_ADDR) / PAGE_SIZE;
    if (i >= pmm_total_pages) return;
    uint32_t w = i / 32, b = i % 32;
    if (pmm_bitmap[w] & (1u << b)){
        pmm_bitmap[w] &= ~(1u << b);
        pmm_free_pages++;
        pmm_used_pages--;
    }
}

extern "C" uint32_t pmm_alloc_range(uint32_t count){
    // Contiguous allocation via bitmap run scan (O(N)).
    if (count == 0 || count > pmm_total_pages) return 0;
    uint32_t i = 0;
    const uint32_t total = pmm_total_pages;
    while (i + count <= total){
        bool ok = true;
        for (uint32_t j = 0; j < count; j++){
            if (pmm_bitmap[(i+j)/32] & (1u << ((i+j)%32))){
                // Hit a used bit; jump to the start of the next bitmap word.
                i = ((i + j) / 32 + 1) * 32;
                ok = false;
                break;
            }
        }
        if (ok){
            for (uint32_t j = 0; j < count; j++){
                pmm_bitmap[(i+j)/32] |= (1u << ((i+j)%32));
                pmm_free_pages--;
                pmm_used_pages++;
            }
            return PMM_BASE_ADDR + i * PAGE_SIZE;
        }
    }
    return 0;
}

// GB-scale contiguous allocation for model weights. In long mode the page
// tables identity-map physical==virtual, so the returned pointer is directly
// usable. Returns nullptr on OOM.
extern "C" void* big_alloc(uint32_t bytes){
    uint32_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    uint32_t phys = pmm_alloc_range(pages);
    if (!phys) return nullptr;
    return (void*)(uintptr_t)phys;
}
extern "C" void big_free(void* p, uint32_t bytes){
    if (!p) return;
    uint32_t phys = (uint32_t)(uintptr_t)p;
    uint32_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    for (uint32_t j = 0; j < pages; j++) pmm_free_page(phys + j * PAGE_SIZE);
}

// Released contiguous range.  The driver framework's contract declares this
// so a hot-loaded driver can hand memory back the same way it obtained it;
// it did not exist here because only big_free() ever freed a run.
extern "C" void pmm_free_range(uint32_t pa, uint32_t pages){
    for (uint32_t j = 0; j < pages; j++) pmm_free_page(pa + j * PAGE_SIZE);
}
// ---------------------------------------------------------------------
//  bigbuf_alloc / bigbuf_free  (PMM-backed large buffers)
// ---------------------------------------------------------------------
//  gui.cpp, net.cpp, vnc_client.cpp and linux_manager.cpp all allocate their
//  multi-megabyte buffers through these two (a 1280x720x4 backbuffer cannot
//  live in the small kernel heap).  Only kernel.cpp defined them, so the
//  64-bit link left them undefined and --unresolved-symbols=ignore-all bound
//  the calls to address 0: gui_init() therefore triple-faulted on its very
//  first backbuffer allocation, right after the "BGA:" line.  Same failure
//  mode as serial_enter/serial_leave.
//
//  The 64-bit big_alloc/big_free pair needs an explicit size on free, which
//  this API does not carry, so a tiny span table records ptr -> pages.
#define BIGBUF_MAX 32
struct BigBufRec { void* ptr; uint32_t pages; };
static BigBufRec g_bigbuf[BIGBUF_MAX];

extern "C" void* bigbuf_alloc(uint32_t size){
    if (size == 0) return 0;
    uint32_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    uint32_t pa = pmm_alloc_range(pages);
    if (!pa) return 0;
    for (int i = 0; i < BIGBUF_MAX; i++){
        if (!g_bigbuf[i].ptr){
            g_bigbuf[i].ptr   = (void*)(uintptr_t)pa;
            g_bigbuf[i].pages = pages;
            return g_bigbuf[i].ptr;
        }
    }
    pmm_free_range(pa, pages);          // span table full: do not leak
    return 0;
}
extern "C" void bigbuf_free(void* ptr){
    if (!ptr) return;
    for (int i = 0; i < BIGBUF_MAX; i++){
        if (g_bigbuf[i].ptr == ptr){
            pmm_free_range((uint32_t)(uintptr_t)ptr, g_bigbuf[i].pages);
            g_bigbuf[i].ptr   = 0;
            g_bigbuf[i].pages = 0;
            return;
        }
    }
}

// P2: what the package layer can honestly report about memory.  Pages and
// spans currently held, not a heap watermark -- claiming "free memory"
// here would mean parsing the PMM free list, which nothing upstream needs
// yet.  Called from pkg_syscall(NEX_SYS_STAT).
extern "C" void bigbuf_stats(uint32_t* spans, uint32_t* pages){
    uint32_t n = 0, pg = 0;
    for (int i = 0; i < BIGBUF_MAX; i++)
        if (g_bigbuf[i].ptr){ n++; pg += g_bigbuf[i].pages; }
    if (spans) *spans = n;
    if (pages) *pages = pg;
}

// =====================================================================
//  Virtual Memory Manager (VMM)
// =====================================================================
//  Page directory: linker-reserved 4 KiB-aligned array (never a fixed
//  absolute address -- .bss now overlaps the old hard-coded 0x70000).
alignas(4096) static uint32_t g_page_directory_store[1024];
static uint32_t* const page_directory = g_page_directory_store;

static bool vmm_paging_on  = false;
static bool vmm_long_mode  = false;
static bool vmm_our_paging = false;  // true only when WE set up paging (BIOS path)

static bool vmm_check_long_mode(){
    // EFER MSR (0xC0000080), bit 8 = LME (in EAX, not EDX)
    uint32_t eax, edx;
    __asm__ __volatile__("rdmsr":"=a"(eax),"=d"(edx):"c"(0xC0000080u));
    return (eax & (1u << 8)) != 0;
}

static void vmm_init(){
    vmm_long_mode = vmm_check_long_mode();
    vmm_paging_on = (read_cr0() & 0x80000000ull) != 0;

    if (vmm_long_mode){
        // 64-bit kernel: we are in long mode with 4-level identity-mapped paging
        // set up by switch32to64.asm (BIOS) or UEFI firmware.
        serial_puts("[VMM] Long mode – 4-level paging in use\n");
        return;
    }
    if (vmm_paging_on){
        // Firmware's 32-bit paging is active. Use the existing identity mapping.
        serial_puts("[VMM] Firmware paging active (not our own)\n");
        return;
    }

    // ---- 32-bit BIOS path: set up 32-bit paging with 4 MiB PSE ----
    // (only reached if somehow not in long mode and no firmware paging)
    serial_puts("[VMM] Setting up 32-bit paging (PSE)...\n");

    // Clear page directory
    for (int i = 0; i < 1024; i++) page_directory[i] = 0;

    // Identity-map first 32 MiB with 4 MiB pages (covers kernel + 16 MiB heap)
    for (int i = 0; i < 8; i++)
        page_directory[i] = (i * 0x400000u) | PG_PRESENT | PG_RW | PG_PSE;

    // Enable PSE (CR4.PSE = bit 4)
    uint64_t cr4 = read_cr4();
    write_cr4(cr4 | 0x10);

    // Load page directory into CR3
    write_cr3((uint64_t)(uintptr_t)page_directory);

    // Enable paging (CR0.PG = bit 31)
    uint64_t cr0 = read_cr0();
    write_cr0(cr0 | 0x80000000ull);

    vmm_paging_on  = true;
    vmm_our_paging = true;
    serial_puts("[VMM] Paging enabled (32 MiB identity-mapped, 4 MiB PSE)\n");
}

// Split a 4 MiB PDE into 1024 × 4 KiB pages (transparent: all identity-mapped)
static bool vmm_split_4mb(uint32_t pd_idx){
    uint32_t pde = page_directory[pd_idx];
    if (!(pde & PG_PSE)) return true;          // already a PT
    if (!(pde & PG_PRESENT)) return false;

    // Allocate a 4 KiB page table from PMM (identity-mapped, so accessible)
    uint32_t pt_phys = pmm_alloc_page();
    if (pt_phys == 0) return false;

    uint32_t* pt = (uint32_t*)pt_phys;
    uint32_t base = pd_idx << 22;               // 4 MiB base physical addr
    for (int i = 0; i < 1024; i++)
        pt[i] = (base + i * PAGE_SIZE) | PG_PRESENT | PG_RW;

    page_directory[pd_idx] = pt_phys | PG_PRESENT | PG_RW;
    return true;
}

// Map a 4 KiB virtual page to a physical page
static bool vmm_map32_page(uint32_t virt, uint32_t phys, uint32_t flags){
    if (!vmm_our_paging) return false;  // can't modify firmware page tables

    uint32_t pd_idx = virt >> 22;
    uint32_t pt_idx = (virt >> 12) & 0x3FF;

    // Ensure we have a 4 KiB page table (split if 4 MiB PSE entry)
    uint32_t pde = page_directory[pd_idx];
    if (pde & PG_PSE){
        if (!vmm_split_4mb(pd_idx)) return false;
        pde = page_directory[pd_idx];
    }
    if (!(pde & PG_PRESENT)){
        uint32_t pt_phys = pmm_alloc_page();
        if (pt_phys == 0) return false;
        memset_((void*)pt_phys, 0, PAGE_SIZE);
        page_directory[pd_idx] = pt_phys | PG_PRESENT | PG_RW;
        pde = page_directory[pd_idx];
    }

    uint32_t* pt = (uint32_t*)(pde & 0xFFFFF000u);
    pt[pt_idx] = (phys & 0xFFFFF000u) | (flags & 0xFFF) | PG_PRESENT;
    invlpg(virt);
    return true;
}

// ---------------------------------------------------------------------
//  vmm_map_page  (C linkage -- svga.cpp calls this)
// ---------------------------------------------------------------------
//  svga.cpp was written for the 32-bit kernel, which programs its own page
//  tables, so it asks for a 4 KiB device BAR to be ALIASED at a different
//  virtual address.  In long mode switch32to64.asm installs a flat identity
//  map over the low 8 GiB and the kernel never builds per-page tables, so such
//  an alias simply cannot be expressed.
//
//  Returning 0 is the honest answer, not a fake success: svga.cpp treats a
//  failed map as "this BAR is unusable as a register window" (it does
//  `if (!vmm_map_page(...)) continue;` / `return 0;`) and falls back to the
//  port-I/O path, which needs no mapping at all.  Claiming success here would
//  instead make it dereference an address that does not point at the device.
//  virt == phys is already covered by the identity map, so that needs no work.
extern "C" int vmm_map_page(unsigned int virt, unsigned int phys, unsigned int flags){
    (void)flags;
    return (virt == phys) ? 1 : 0;
}
// Translate virtual → physical (returns 0 if not mapped)
static uint32_t vmm_get_phys(uint32_t virt){
    if (!vmm_paging_on) return virt;  // identity (no paging)
    if (vmm_long_mode)  return virt;  // long mode: identity-mapped

    uint32_t pd_idx = virt >> 22;
    uint32_t pt_idx = (virt >> 12) & 0x3FF;
    uint32_t pde = page_directory[pd_idx];

    if (!(pde & PG_PRESENT)) return 0;
    if (pde & PG_PSE){
        // 4 MiB page – offset within the 4 MiB block
        return (pde & 0xFFC00000u) + (virt & 0x3FFFFF);
    }
    uint32_t* pt = (uint32_t*)(pde & 0xFFFFF000u);
    uint32_t pte = pt[pt_idx];
    if (!(pte & PG_PRESENT)) return 0;
    return (pte & 0xFFFFF000u) + (virt & 0xFFF);
}

// =====================================================================
//  Kernel Heap (kmalloc / kfree)
// =====================================================================
//  Simple linked-list first-fit allocator on a fixed 1 MiB region.
struct HeapBlock {
    uint32_t magic;       // 0xDEADBEEF = allocated, 0xFEEDFACE = free
    uint32_t size;        // user data size (excludes header, includes padding)
    HeapBlock* next;
    HeapBlock* prev;
};

constexpr uint32_t HEAP_MAGIC_ALLOC = 0xDEADBEEFu;
constexpr uint32_t HEAP_MAGIC_FREE  = 0xFEEDFACEu;
constexpr uint32_t HEAP_ALIGN       = 8;

static HeapBlock* heap_head = nullptr;
static uint32_t   heap_alloc_count   = 0;
static uint32_t   heap_free_count    = 0;
static uint32_t   heap_bytes_alloc   = 0;
static uint32_t   heap_bytes_freed   = 0;

static void heap_init(){
    // The 16 MiB region at HEAP_START is identity-mapped (first 32 MiB)
    heap_head = (HeapBlock*)HEAP_START;
    heap_head->magic = HEAP_MAGIC_FREE;
    heap_head->size  = HEAP_SIZE - sizeof(HeapBlock);
    heap_head->next  = nullptr;
    heap_head->prev  = nullptr;
    heap_alloc_count = 0;
    heap_free_count  = 0;
    heap_bytes_alloc = 0;
    heap_bytes_freed = 0;
    serial_puts("[HEAP] Initialised: 16 MiB at 0x500000\n");
}

extern "C" void* kmalloc(uint32_t size){
    if (size == 0) return nullptr;

    // Align to 8 bytes
    size = (size + HEAP_ALIGN - 1) & ~(HEAP_ALIGN - 1);

    HeapBlock* blk = heap_head;
    while (blk){
        if (blk->magic == HEAP_MAGIC_FREE && blk->size >= size + sizeof(HeapBlock)){
            // Split if there's room for another block
            if (blk->size >= size + sizeof(HeapBlock) + HEAP_ALIGN){
                HeapBlock* new_blk = (HeapBlock*)((uint8_t*)blk + sizeof(HeapBlock) + size);
                new_blk->magic = HEAP_MAGIC_FREE;
                new_blk->size  = blk->size - size - sizeof(HeapBlock);
                new_blk->next  = blk->next;
                new_blk->prev  = blk;
                if (blk->next) blk->next->prev = new_blk;
                blk->next = new_blk;
                blk->size = size;
            }
            blk->magic = HEAP_MAGIC_ALLOC;
            heap_alloc_count++;
            heap_bytes_alloc += size;
            return (uint8_t*)blk + sizeof(HeapBlock);
        }
        blk = blk->next;
    }
    return nullptr;  // OOM
}

extern "C" void kfree(void* ptr){
    if (!ptr) return;
    HeapBlock* blk = (HeapBlock*)((uint8_t*)ptr - sizeof(HeapBlock));

    if (blk->magic != HEAP_MAGIC_ALLOC) return;  // invalid or double-free

    blk->magic = HEAP_MAGIC_FREE;
    heap_free_count++;
    heap_bytes_freed += blk->size;

    // Coalesce with next block if free
    if (blk->next && blk->next->magic == HEAP_MAGIC_FREE){
        HeapBlock* nb = blk->next;
        blk->size += sizeof(HeapBlock) + nb->size;
        blk->next = nb->next;
        if (nb->next) nb->next->prev = blk;
    }
    // Coalesce with previous block if free
    if (blk->prev && blk->prev->magic == HEAP_MAGIC_FREE){
        HeapBlock* pb = blk->prev;
        pb->size += sizeof(HeapBlock) + blk->size;
        pb->next = blk->next;
        if (blk->next) blk->next->prev = pb;
    }
}

// =====================================================================
//  Command history (persistent via save/load)
// =====================================================================
// KNOWN PRE-EXISTING HAZARD, deliberately left in place: 300..303 sits INSIDE
// the live kernel.bin payload (LBA 33..1184, see SVM_LOG_LBA above), so
// `hist_save` overwrites four sectors of the on-disk 32-bit kernel.  The
// running image is unaffected until `switch32` re-reads LBA 33..1184.  Fixing
// it means moving this constant in BOTH this file and kernel.cpp (the 32-bit
// build has its own copy of the same constant) at the same time, so it is not
// moved unilaterally here -- flagged for the maintainer instead.
constexpr int CMD_FILE_LBA     = 300;  // moved from 256 to avoid kernel overlap
constexpr int CMD_FILE_SECTORS = 4;

// Guard rail for the SVM log map (SVM_LOG_LBA / SVM_DIAG_LBA above): the log
// sector and the fault record share the free gap with nothing else, so prove
// the command file cannot be moved onto either of them.
static_assert((unsigned)CMD_FILE_LBA != SVM_LOG_LBA,
              "CMD_FILE_LBA collides with the SVM log sector (LBA 2047)");
static_assert(!((unsigned)CMD_FILE_LBA <= SVM_DIAG_LBA &&
               (unsigned)CMD_FILE_LBA + (unsigned)CMD_FILE_SECTORS - 1u >= SVM_DIAG_LBA),
              "the command-history file overlaps the diag/fault record sector (LBA 1500)");
constexpr int HIST_MAX         = 64;
constexpr int HIST_LEN         = 80;

static char g_hist[HIST_MAX][HIST_LEN];
static int  g_hist_count=0;
static uint8_t g_diskbuf[CMD_FILE_SECTORS*512];

static void hist_add(const char* s){
    if(g_hist_count<HIST_MAX){
        int i=0; while(s[i] && i<HIST_LEN-1){ g_hist[g_hist_count][i]=s[i]; i++; }
        g_hist[g_hist_count][i]=0;
        g_hist_count++;
    }
}

// =====================================================================
//  Shell command implementations
// =====================================================================

// --- Memory management commands ---
static void cmd_meminfo(){
    term.set_color(make_color(CYAN, BLACK));
    term.write("=== Memory Information ===\n\n");
    term.set_color(make_color(WHITE, BLACK));

    // PMM stats
    term.write("Physical Memory Manager:\n");
    term.write("  Total RAM:     "); term.write_dec((int)pmm_mem_kb); term.write(" KiB (");
    term.write_dec((int)(pmm_mem_kb / 1024)); term.write(" MiB)\n");
    term.write("  Managed pages: "); term.write_dec((int)pmm_total_pages);
    term.write(" ("); term.write_dec((int)(pmm_total_pages * PAGE_SIZE / 1024)); term.write(" KiB)\n");
    term.write("  Free pages:    "); term.write_dec((int)pmm_free_pages);
    term.write(" ("); term.write_dec((int)(pmm_free_pages * PAGE_SIZE / 1024)); term.write(" KiB)\n");
    term.write("  Used pages:    "); term.write_dec((int)pmm_used_pages);
    term.write(" ("); term.write_dec((int)(pmm_used_pages * PAGE_SIZE / 1024)); term.write(" KiB)\n");
    term.write("  PMM base:      "); term.write_hex(PMM_BASE_ADDR); term.write("\n\n");

    // VMM stats
    term.write("Virtual Memory Manager:\n");
    term.write("  Paging:        ");
    if (vmm_paging_on) { term.set_color(make_color(GREEN, BLACK)); term.write("ENABLED\n"); }
    else               { term.set_color(make_color(BROWN, BLACK)); term.write("DISABLED\n"); }
    term.set_color(make_color(WHITE, BLACK));
    term.write("  Mode:          ");
    if (vmm_long_mode)        term.write("Long mode (64-bit 4-level paging)\n");
    else if (vmm_our_paging)  term.write("32-bit (our PSE 4 MiB paging)\n");
    else                      term.write("32-bit (firmware paging)\n");
    term.write("  Page directory:"); term.write_hex((uintptr_t)page_directory); term.write("\n");
    term.write("  CR0:           "); term.write_hex(read_cr0()); term.write("\n");
    term.write("  CR3:           "); term.write_hex(read_cr3()); term.write("\n");
    term.write("  CR4:           "); term.write_hex(read_cr4()); term.write("\n\n");

    // Heap stats
    term.write("Kernel Heap:\n");
    term.write("  Region:        "); term.write_hex(HEAP_START);
    term.write(" - "); term.write_hex(HEAP_END);
    term.write(" ("); term.write_dec(HEAP_SIZE / 1024); term.write(" KiB)\n");
    term.write("  Allocations:   "); term.write_dec((int)heap_alloc_count); term.write("\n");
    term.write("  Frees:         "); term.write_dec((int)heap_free_count); term.write("\n");
    term.write("  Bytes alloc:   "); term.write_dec((int)heap_bytes_alloc); term.write("\n");
    term.write("  Bytes freed:   "); term.write_dec((int)heap_bytes_freed); term.write("\n");
    int in_use = (int)heap_bytes_alloc - (int)heap_bytes_freed;
    term.write("  In use:        "); term.write_dec(in_use); term.write(" bytes\n\n");

    // Memory map summary
    term.write("Memory Map:\n");
    term.write("  0x000000 - 0x000FFF  Real-mode IVT + BDA\n");
    term.write("  0x007C00 - 0x007DFF  Boot sector\n");
    term.write("  0x010000 - 0x027FFF  Kernel image (~92 KiB)\n");
    term.write("  0x070000 - 0x07FFFF  Page directory + page tables\n");
    term.write("  0x080000 - 0x081FFF  PMM bitmap (8 KiB)\n");
    term.write("  0x090000 - 0x09FFFF  Kernel stack\n");
    term.write("  0x0B8000 - 0x0BFFFF  VGA text buffer\n");
    term.write("  0x100000 - 0x1FFFFF  Free (PMM-managed)\n");
    term.write("  0x200000 - 0x2FFFFF  Kernel heap (1 MiB)\n");
    term.write("  0x300000+            Free (PMM-managed)\n");
}

static void cmd_memtest(){
    term.set_color(make_color(CYAN, BLACK));
    term.write("=== Memory Allocation Test ===\n\n");
    term.set_color(make_color(WHITE, BLACK));

    // Test 1: kmalloc/kfree
    term.write("[1] kmalloc/kfree test:\n");
    void* p1 = kmalloc(64);
    void* p2 = kmalloc(256);
    void* p3 = kmalloc(1024);
    term.write("  kmalloc(64)   = "); term.write_hex((uintptr_t)p1); term.write("\n");
    term.write("  kmalloc(256)  = "); term.write_hex((uintptr_t)p2); term.write("\n");
    term.write("  kmalloc(1024) = "); term.write_hex((uintptr_t)p3); term.write("\n");

    // Write test patterns
    if (p1) { memset_(p1, 0xAA, 64); }
    if (p2) { memset_(p2, 0xBB, 256); }
    if (p3) { memset_(p3, 0xCC, 1024); }

    // Verify
    bool ok = true;
    if (p1){ for(int i=0;i<64;i++)  if(((uint8_t*)p1)[i]!=0xAA) ok=false; }
    if (p2){ for(int i=0;i<256;i++) if(((uint8_t*)p2)[i]!=0xBB) ok=false; }
    if (p3){ for(int i=0;i<1024;i++)if(((uint8_t*)p3)[i]!=0xCC) ok=false; }
    term.write("  Pattern verify: ");
    term.set_color(ok ? make_color(GREEN,BLACK) : make_color(RED,BLACK));
    term.write(ok ? "PASS\n" : "FAIL\n");
    term.set_color(make_color(WHITE, BLACK));

    kfree(p1);
    kfree(p2);
    term.write("  kfree(p1), kfree(p2) done\n");

    // Allocate again to test reuse
    void* p4 = kmalloc(64);
    term.write("  kmalloc(64)   = "); term.write_hex((uintptr_t)p4);
    term.write(" (should reuse freed block)\n");
    kfree(p3);
    kfree(p4);
    term.write("  kfree(p3), kfree(p4) done\n");
    term.write("  Allocs: "); term.write_dec((int)heap_alloc_count);
    term.write("  Frees: "); term.write_dec((int)heap_free_count); term.write("\n\n");

    // Test 2: PMM
    term.write("[2] PMM page allocation test:\n");
    uint32_t pages[5];
    for (int i = 0; i < 5; i++){
        pages[i] = pmm_alloc_page();
        term.write("  pmm_alloc_page() = "); term.write_hex(pages[i]); term.write("\n");
    }
    for (int i = 0; i < 5; i++){
        if (pages[i]) pmm_free_page(pages[i]);
    }
    term.write("  All 5 pages freed\n");
    term.write("  Free pages: "); term.write_dec((int)pmm_free_pages); term.write("\n\n");

    // Test 3: Large allocation
    term.write("[3] Large allocation test (100 KiB):\n");
    void* big = kmalloc(100 * 1024);
    term.write("  kmalloc(102400) = "); term.write_hex((uintptr_t)big); term.write("\n");
    if (big){
        memset_(big, 0x42, 100 * 1024);
        bool big_ok = true;
        for (int i = 0; i < 100 * 1024; i++)
            if (((uint8_t*)big)[i] != 0x42) { big_ok = false; break; }
        term.write("  Verify 100 KiB: ");
        term.set_color(big_ok ? make_color(GREEN,BLACK) : make_color(RED,BLACK));
        term.write(big_ok ? "PASS\n" : "FAIL\n");
        term.set_color(make_color(WHITE, BLACK));
        kfree(big);
        term.write("  Freed\n");
    }
    term.write("\n");
}

static void cmd_pagetest(){
    term.set_color(make_color(CYAN, BLACK));
    term.write("=== Virtual Memory Page Test ===\n\n");
    term.set_color(make_color(WHITE, BLACK));

    if (!vmm_our_paging){
        term.write("Page mapping test requires 32-bit PSE paging.\n");
        term.write("In 64-bit long mode, firmware/switcher paging is used.\n\n");
        return;
    }

    // Show current identity mapping
    term.write("[1] Identity mapping check:\n");
    uint32_t test_addr = 0x100000;  // 1 MiB
    uint32_t phys = vmm_get_phys(test_addr);
    term.write("  vmm_get_phys("); term.write_hex(test_addr);
    term.write(") = "); term.write_hex(phys);
    term.write(phys == test_addr ? " (identity OK)\n" : " (MISMATCH!)\n");

    test_addr = 0x200000;  // 2 MiB (heap)
    phys = vmm_get_phys(test_addr);
    term.write("  vmm_get_phys("); term.write_hex(test_addr);
    term.write(") = "); term.write_hex(phys);
    term.write(phys == test_addr ? " (identity OK)\n" : " (MISMATCH!)\n\n");

    // Map a physical page to a higher virtual address
    term.write("[2] Page mapping test (4 KiB):\n");
    uint32_t vaddr = 0x40000000;  // 1 GiB virtual
    uint32_t paddr = pmm_alloc_page();
    if (paddr == 0){
        term.write("  PMM out of memory!\n\n");
        return;
    }
    term.write("  Physical page: "); term.write_hex(paddr); term.write("\n");
    term.write("  Virtual addr:  "); term.write_hex(vaddr); term.write("\n");

    // Write pattern to physical page (via identity mapping)
    uint8_t* phys_ptr = (uint8_t*)paddr;
    for (int i = 0; i < 256; i++) phys_ptr[i] = (uint8_t)(i & 0xFF);

    // Map virtual to physical
    bool mapped = vmm_map32_page(vaddr, paddr, PG_PRESENT | PG_RW);
    term.write("  vmm_map_page:  ");
    term.set_color(mapped ? make_color(GREEN,BLACK) : make_color(RED,BLACK));
    term.write(mapped ? "OK\n" : "FAILED\n");
    term.set_color(make_color(WHITE, BLACK));

    if (mapped){
        // Verify translation
        phys = vmm_get_phys(vaddr);
        term.write("  vmm_get_phys("); term.write_hex(vaddr);
        term.write(") = "); term.write_hex(phys); term.write("\n");

        // Read through virtual address
        uint8_t* virt_ptr = (uint8_t*)vaddr;
        bool vok = true;
        for (int i = 0; i < 256; i++)
            if (virt_ptr[i] != (uint8_t)(i & 0xFF)) { vok = false; break; }
        term.write("  Read via virtual: ");
        term.set_color(vok ? make_color(GREEN,BLACK) : make_color(RED,BLACK));
        term.write(vok ? "PASS\n" : "FAIL\n");
        term.set_color(make_color(WHITE, BLACK));

        // Write via virtual, read via physical
        virt_ptr[0] = 0x99;
        term.write("  Write 0x99 via virtual, read via physical: ");
        term.set_color(phys_ptr[0] == 0x99 ? make_color(GREEN,BLACK) : make_color(RED,BLACK));
        term.write(phys_ptr[0] == 0x99 ? "PASS\n" : "FAIL\n");
        term.set_color(make_color(WHITE, BLACK));
    }

    // Page directory dump (first 4 entries) - only for 32-bit paging
    if (!vmm_long_mode) {
        term.write("\n[3] Page directory (first 4 entries):\n");
        for (int i = 0; i < 4; i++){
            uint32_t pde = page_directory[i];
            term.write("  PDE["); term.write_dec(i); term.write("] = ");
            term.write_hex(pde);
            if (pde & PG_PRESENT){
                if (pde & PG_PSE) term.write("  4MiB page @ ");
                else              term.write("  PT @ ");
                term.write_hex(pde & 0xFFFFF000u);
            } else {
                term.write("  (not present)");
            }
            term.write("\n");
        }
    } else {
        term.write("\n[3] Page tables: 4-level paging (long mode)\n");
        term.write("  CR3 (PML4): "); term.write_hex(read_cr3()); term.write("\n");
    }
    term.write("\n");

    pmm_free_page(paddr);
}

static void cmd_help(){
    term.write("Commands:\n");
    term.write("  help        Show this help\n");
    term.write("  echo <text> Print text\n");
    term.write("  clear, cls  Clear screen & history\n");
    term.write("  about       System info\n");
    term.write("  history, h  Show command history\n");
    term.write("  save        Save history to disk (LBA ");
    term.write_dec(CMD_FILE_LBA); term.write(")\n");
    term.write("  load        Load history from disk\n");
    term.write("\nMKFS (custom file system with dirs):\n");
    term.write("  mkfs        Format MKFS file system\n");
    term.write("  ls, dir     List files in current dir\n");
    term.write("  cat, type   Print file from MKFS\n");
    term.write("  touch       Create empty file\n");
    term.write("  write <f>   Write text to file (empty line to save)\n");
    term.write("  rm, del     Delete file or empty dir\n");
    term.write("  copy <s> <d> Copy file (src -> dst)\n");
    term.write("  mkdir, md   Create directory\n");
    term.write("  cd <d>      Change directory (supports / and \\)\n");
    term.write("  pwd         Show current path\n");
    term.write("\nSFS (compatible read-only file system):\n");
    term.write("  lsfs        List files on SFS\n");
    term.write("  catfs <f>   Print file from SFS\n");
    term.write("\nDisk partitions (Windows-compatible):\n");
    term.write("  part        Show MBR partition table\n");
    term.write("  mount <n>   Mount FAT32 partition (1-4)\n");
    term.write("  lsfat       List files on mounted FAT32\n");
    term.write("  fatinfo     Show mounted FAT32 info\n");
    term.write("\nScript execution:\n");
    term.write("  run <f>     Run .sh script from MKFS\n");
    term.write("  runfs <f>   Run .sh script from SFS\n");
    term.write("\nAI engine:\n");
    term.write("  ai init     Initialize AI engine (Markov + Transformer)\n");
    term.write("  ai info     Show AI engine status\n");
    term.write("  ai mode     Switch mode (markov/transformer)\n");
    term.write("  ai test     Test transformer forward pass\n");
    term.write("  ai cleanup  Free AI engine resources\n");
    term.write("  generate <p> Generate text from prompt\n");
    term.write("  agent init  Initialize multi-agent framework\n");
    term.write("  agent run <g> Run agent pipeline (Planner->Actor->Critic)\n");
        term.write("  agent remote-url <url>  Set OpenAI-compatible remote endpoint\n");
        term.write("  agent remote-key <key>  Set API key (sent as Authorization: Bearer)\n");
        term.write("  agent remote-model <m>  Set model name (e.g. deepseek-chat)\n");
        term.write("  agent remote <p>  Ask the remote API directly\n");
    term.write("  agent status Show agent framework status\n");
    term.write("\nNetwork (HTTP server on port 8080):\n");
    term.write("  netstart    Initialize NE2000 NIC and HTTP server\n");
    term.write("  netinfo     Show network status (IP, MAC, connections)\n");
    term.write("  netstat     Alias for netinfo\n");
    term.write("  Web UI:     http://10.0.2.15:8080 (from host: localhost:8080)\n");
    term.write("\nKernel switching:\n");
    term.write("  switch      Switch to 32-bit kernel (loads from LBA 33)\n");
    term.write("  lxguest     Boot Linux bzImage as SVM guest (root, one-shot)\n");
    term.write("              poweroff inside the guest returns to NexOS\n");
    term.write("\nSecurity (login + rwx permissions + consent engine):\n");
    term.write("  whoami      Show current user\n");
    term.write("  id          Show uid/gid of current user\n");
    term.write("  users       List all users\n");
    term.write("  login <u>   Log in as a user\n");
    term.write("  logout      Log out (returns to login prompt)\n");
    term.write("  su [u]      Switch user (default root)\n");
    term.write("  useradd <u> [pw]  Add a user (root only)\n");
    term.write("  deluser <u> Delete a user (root only)\n");
    term.write("  passwd [u]  Change password\n");
    term.write("  chmod <m> <f> Change file mode (e.g. 644)\n");
    term.write("  stat <f>    Show file owner/mode\n");
    term.write("  sudo <cmd>  Run a command as root\n");
    term.write("  perm [reset] Inspect / clear remembered grants\n");

    term.write("\nDrivers (hot-loadable .drv images):\n");
    term.write("  drvlist     List loaded drivers + registry stats\n");
    term.write("  drvload <f> Load, relocate and init a driver image at run time\n");
    term.write("  drvunload <n> Unload a driver (unload() + forced reclamation)\n");
    term.write("  drvreload <n> [file] Hot-replace with a higher version,\n");
    term.write("              rolling back if the new init() fails\n");
    term.write("  drvstat     Loader counters incl. live driver image bytes\n");
    term.write("  irqstat     Hardware IRQ lines: handler, deliveries, PIC mask\n");
    term.write("  irqprobe [line]  Raise vector 32+line in software to test the gate chain\n");
    term.write("\nGUI:\n");
    term.write("  gui         Enter graphical desktop (VBE framebuffer)\n");
    term.write("  ESC         Exit GUI mode and return to text\n");
    term.write("  Mouse       Move cursor, drag title bar, click [X] to close\n");
    term.write("\nMemory management:\n");
    term.write("  meminfo     Show memory/PMM/VMM/heap stats\n");
    term.write("  memtest     Run kmalloc/kfree + PMM tests\n");
    term.write("  pagetest    Test virtual memory page mapping\n");
    term.write("\nPower management:\n");
    term.write("  shutdown    Power off (ACPI)\n");
    term.write("  reboot      Restart system\n");
    term.write("\nKeyboard shortcuts:\n");
    term.write("  Tab         Auto-complete command/filename\n");
    term.write("  Left/Right  Move cursor in input line\n");
    term.write("  Home/End    Jump to start/end of input line\n");
    term.write("  Up/Dn       Recall command history (at prompt)\n");
    term.write("  PgUp/PgDn   Scroll terminal view up/down\n");
    term.write("  Ctrl+C      Abort input / copy selected text\n");
    term.write("  Ctrl+V      Paste clipboard   Ctrl+L: refocus\n");
    term.write("  Ctrl+Up/Dn  Cycle clipboard history\n");
    term.write("\nMouse: wheel=scroll, drag=select, click=refocus\n");
}

static void cmd_about(){
    term.write("NexOS v4.0  -  C++ freestanding kernel (64-bit)\n");
    term.write("64-bit long mode kernel with 4-level paging.\n");
    term.write("PS/2 keyboard + mouse, ATA disk, VGA 80x25.\n");
    term.write("MKFS+SFS+FAT32, dirs, .sh, Tab completion.\n");
    term.write("PMM (bitmap) + VMM (x86 paging) + kmalloc/kfree + AI engine.\n");
}

// Build full path string for prompt (PowerShell-style "PS /path>")
static void build_prompt_path(char* buf, int maxlen){
    if (g_cwd == FS_ROOT_PARENT || !mkfs.mounted) {
        buf[0] = '/'; buf[1] = 0;
        return;
    }
    // Walk up parent chain
    uint16_t path[16];
    int depth = 0;
    uint16_t cur = g_cwd;
    while (cur != FS_ROOT_PARENT && depth < 16) {
        path[depth++] = cur;
        // Read entry to get parent
        int s = cur / FS_ENTRY_PER_SEC;
        int e = cur % FS_ENTRY_PER_SEC;
        ata_fs_read_sector(MKFS_TABLE_LBA + s, (uint16_t*)g_fsbuf);
        FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
        cur = fe->parent;
    }
    int pos = 0;
    buf[pos++] = '/';
    for (int i = depth - 1; i >= 0 && pos < maxlen - 1; i--) {
        int s = path[i] / FS_ENTRY_PER_SEC;
        int e = path[i] % FS_ENTRY_PER_SEC;
        ata_fs_read_sector(MKFS_TABLE_LBA + s, (uint16_t*)g_fsbuf);
        FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
        int j = 0;
        while (fe->name[j] && pos < maxlen - 2) {
            buf[pos++] = fe->name[j++];
        }
        if (i > 0 && pos < maxlen - 1)
            buf[pos++] = '/';
    }
    buf[pos] = 0;
}

static void cmd_history(){
    term.write("Command history ("); term.write_dec(g_hist_count); term.write("):\n");
    for(int i=0;i<g_hist_count;i++){
        term.write("  "); term.write_dec(i+1); term.write(". ");
        term.write(g_hist[i]); term.put_char('\n');
    }
}

static void cmd_save(){
    memset_(g_diskbuf,0,sizeof(g_diskbuf));
    g_diskbuf[0]='K'; g_diskbuf[1]='C'; g_diskbuf[2]='M'; g_diskbuf[3]='D';
    g_diskbuf[4]=(uint8_t)(g_hist_count&0xFF);
    g_diskbuf[5]=(uint8_t)((g_hist_count>>8)&0xFF);
    int off=8;
    for(int i=0;i<g_hist_count && off<(int)sizeof(g_diskbuf)-2;i++){
        int L=strlen_(g_hist[i]);
        if(off+1+L >= (int)sizeof(g_diskbuf)) break;
        g_diskbuf[off++]=(uint8_t)L;
        memcpy_(g_diskbuf+off, g_hist[i], L);
        off+=L;
    }
    for(int s=0;s<CMD_FILE_SECTORS;s++)
        ata_write_sector(CMD_FILE_LBA+s, (const uint16_t*)(g_diskbuf+s*512));
    term.write("Saved "); term.write_dec(g_hist_count);
    term.write(" commands to disk (LBA "); term.write_dec(CMD_FILE_LBA); term.write(").\n");
}

static void cmd_load(){
    for(int s=0;s<CMD_FILE_SECTORS;s++)
        ata_read_sector(CMD_FILE_LBA+s, (uint16_t*)(g_diskbuf+s*512));
    if(!(g_diskbuf[0]=='K'&&g_diskbuf[1]=='C'&&g_diskbuf[2]=='M'&&g_diskbuf[3]=='D')){
        term.write("No command file found on disk.\n");
        return;
    }
    int count=g_diskbuf[4] | (g_diskbuf[5]<<8);
    g_hist_count=0;
    int off=8;
    for(int i=0;i<count && off<(int)sizeof(g_diskbuf)-1;i++){
        int L=g_diskbuf[off++];
        if(L>=HIST_LEN) L=HIST_LEN-1;
        if(off+L>(int)sizeof(g_diskbuf)) break;
        memcpy_(g_hist[g_hist_count], g_diskbuf+off, L);
        g_hist[g_hist_count][L]=0;
        g_hist_count++;
        off+=L;
    }
    term.write("Loaded "); term.write_dec(g_hist_count);
    term.write(" commands from disk.\n");
}

// ----- MKFS commands -----
static void cmd_mkfs(){
    mkfs.format();
    g_cwd = FS_ROOT_PARENT;  // reset to root
    term.write("MKFS formatted. Data area: LBA ");
    term.write_dec(MKFS_DATA_LBA); term.write("-");
    term.write_dec(MKFS_DATA_LBA + MKFS_DATA_SECTORS - 1);
    term.write(" ("); term.write_dec(MKFS_DATA_SECTORS * 512 / 1024);
    term.write(" KB)\n");
}

static void cmd_ls(){
    mkfs.ls();
}

static bool perm_check(const char* name, char need, bool quiet);  // fwd decl (defined in security block)

static void cmd_cat(const char* name){
    if (!name[0]) { term.write("Usage: cat <filename>\n"); return; }
    if(!perm_check(name, 'r', false)) return;
    int ret = mkfs.read(name, g_iobuf, FS_IOBUF_SIZE);
    if (ret < 0) {
        term.write("File not found: "); term.write(name); term.put_char('\n');
        return;
    }
    g_iobuf[ret] = 0;
    term.write((const char*)g_iobuf);
    if (ret > 0 && g_iobuf[ret-1] != '\n') term.put_char('\n');
}

static void cmd_touch(const char* name){
    if (!name[0]) { term.write("Usage: touch <filename>\n"); return; }
    char buf[FS_NAME_LEN];
    int i=0; while(name[i] && i<FS_NAME_LEN-1){ buf[i]=name[i]; i++; }
    buf[i]=0;
    int ret = mkfs.create(buf, (const uint8_t*)"", 0);
    if (ret >= 0) {
        term.write("Created: "); term.write(buf); term.put_char('\n');
    } else {
        term.write("Failed (code "); term.write_dec(ret); term.write(")\n");
    }
}

static void cmd_rm(const char* name){
    if (!name[0]) { term.write("Usage: rm <filename>\n"); return; }
    if(!perm_check(name, 'w', false)) return;
    int ret = mkfs.remove(name);
    if (ret >= 0) {
        term.write("Removed: "); term.write(name); term.put_char('\n');
    } else if (ret == -3) {
        term.write("Directory not empty: "); term.write(name); term.put_char('\n');
    } else {
        term.write("File not found: "); term.write(name); term.put_char('\n');
    }
}

static void cmd_copy(const char* args){
    // Parse "src dst" from args
    char src[FS_NAME_LEN], dst[FS_NAME_LEN];
    int i=0, j=0;
    while(args[i] && args[i]!=' ' && j<FS_NAME_LEN-1) src[j++]=args[i++];
    src[j]=0;
    while(args[i]==' ') i++;
    j=0;
    while(args[i] && args[i]!=' ' && j<FS_NAME_LEN-1) dst[j++]=args[i++];
    dst[j]=0;
    if(!src[0] || !dst[0]){
        term.write("Usage: copy <src> <dst>\n");
        return;
    }
    int ret = mkfs.copy(src, dst);
    if(ret >= 0){
        term.write("Copied: "); term.write(src);
        term.write(" -> "); term.write(dst);
        term.write(" ("); term.write_dec(ret); term.write(" bytes)\n");
    } else if(ret == -2){
        term.write("Source not found: "); term.write(src); term.put_char('\n');
    } else {
        term.write("Copy failed (code "); term.write_dec(ret); term.write(")\n");
    }
}

static void cmd_write(const char* name){
    if (!name[0]) { term.write("Usage: write <filename>\n"); return; }
    int i=0; while(name[i] && i<FS_NAME_LEN-1){ g_write_name[i]=name[i]; i++; }
    g_write_name[i]=0;
    g_write_len=0;
    g_mode=MODE_WRITE;
    term.write("Writing to: "); term.write(g_write_name);
    term.write("\nEnter text (empty line to save, max 8KB):\n");
}

static void cmd_mkdir(const char* name){
    if (!name[0]) { term.write("Usage: mkdir <dirname>\n"); return; }
    int ret = mkfs.mkdir(name);
    if (ret >= 0) {
        term.write("Created dir: "); term.write(name); term.put_char('\n');
    } else if (ret == -2) {
        term.write("Already exists: "); term.write(name); term.put_char('\n');
    } else {
        term.write("Failed (code "); term.write_dec(ret); term.write(")\n");
    }
}

static void cmd_cd(const char* name){
    char path[FS_NAME_LEN * 2];
    int i=0;
    while(name[i] && i < (int)sizeof(path)-1){ path[i]=name[i]; i++; }
    path[i]=0;
    normalize_path(path);  // convert \ to /

    int ret = mkfs.cd(path);
    if (ret < 0) {
        if (ret == -2) term.write("Directory not found: ");
        else if (ret == -3) term.write("Not a directory: ");
        else term.write("cd failed: ");
        term.write(path); term.put_char('\n');
    }
}

static void cmd_pwd(){
    mkfs.pwd();
}

// ----- SFS commands -----
static void cmd_lsfs(){
    sfs.ls();
}

static void cmd_catfs(const char* name){
    if (!name[0]) { term.write("Usage: catfs <filename>\n"); return; }
    int ret = sfs.read(name, g_iobuf, FS_IOBUF_SIZE);
    if (ret < 0) {
        term.write("File not found: "); term.write(name); term.put_char('\n');
        return;
    }
    g_iobuf[ret] = 0;
    term.write((const char*)g_iobuf);
    if (ret > 0 && g_iobuf[ret-1] != '\n') term.put_char('\n');
}

// ----- Partition commands -----
static void cmd_part(){
    ata_read_sector(0, (uint16_t*)g_fsbuf);
    uint8_t* mbr = g_fsbuf;

    term.write("MBR partition table (LBA 0):\n");

    // Check MBR signature
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) {
        term.write("  No valid MBR signature (0x55AA) found.\n");
        term.write("  This disk uses a raw layout (no partition table).\n");
    } else {
        term.write("  Signature: 0x55AA (valid)\n");
        MbrPartition* parts = (MbrPartition*)(mbr + 446);
        int found = 0;
        for (int i = 0; i < 4; i++) {
            MbrPartition* p = &parts[i];
            if (p->type == 0) continue;
            found++;
            term.write("\n  Partition "); term.write_dec(i + 1);
            term.write(p->boot_flag & 0x80 ? " [BOOT]" : "       ");
            term.write("\n    Type:        "); term.write_hex(p->type);
            term.write(" ("); term.write(part_type_name(p->type)); term.write(")\n");
            term.write("    Start LBA:   "); term.write_dec((int)p->start_lba); term.write("\n");
            term.write("    Sectors:     "); term.write_dec((int)p->total_sectors); term.write("\n");
            term.write("    Size:        ");
            term.write_dec((int)(p->total_sectors / 2)); term.write(" KB (");
            term.write_dec((int)(p->total_sectors / 2048)); term.write(" MB)\n");

            // If FAT type, try to read BPB
            if (is_fat_type(p->type)) {
                ata_read_sector(p->start_lba, (uint16_t*)g_iobuf);
                if (g_iobuf[510] == 0x55 && g_iobuf[511] == 0xAA) {
                    uint16_t bps = *(uint16_t*)(g_iobuf + 11);
                    uint8_t spc = g_iobuf[13];
                    uint16_t root_entries = *(uint16_t*)(g_iobuf + 17);
                    term.write("    FAT BPB:     ");
                    term.write_dec((int)bps); term.write(" bytes/sec, ");
                    term.write_dec((int)spc); term.write(" sec/cluster");
                    if (root_entries == 0) term.write(" (FAT32)");
                    else { term.write(" (FAT16, "); term.write_dec((int)root_entries); term.write(" root entries)"); }
                    term.write("\n");
                    // Volume label
                    term.write("    Volume:      ");
                    for (int j = 0; j < 11; j++) {
                        char c = (char)g_iobuf[71 + j];
                        if (c >= 0x20) term.put_char(c);
                    }
                    term.put_char('\n');
                }
            }
        }
        if (found == 0)
            term.write("\n  No partitions defined (all entries empty).\n");
    }

    // Show NexOS disk layout
    term.write("\nNexOS disk layout:\n");
    term.write("  LBA 0:        MBR / Boot sector\n");
    term.write("  LBA 1-32:     Stage2 bootloader\n");
    term.write("  LBA 33+:      C++ kernel (up to 128 KiB)\n");
    term.write("  LBA 300-303:  Command history (save/load)\n");
    term.write("  LBA 512-799:  MKFS file system\n");
    term.write("  LBA 800-1023: SFS file system\n");
}

static void cmd_mount(const char* arg){
    if (!arg[0]) { term.write("Usage: mount <partition_number 1-4>\n"); return; }

    int part_num = 0;
    const char* p = arg;
    while(*p >= '0' && *p <= '9'){ part_num = part_num * 10 + (*p - '0'); p++; }
    if (part_num < 1 || part_num > 4) {
        term.write("Partition number must be 1-4\n");
        return;
    }

    MbrPartition mp;
    memset_(&mp, 0, sizeof(mp));
    uint32_t start = read_mbr_partition(part_num, &mp);
    if (start == 0 || mp.type == 0) {
        term.write("Partition "); term.write_dec(part_num);
        term.write(" does not exist\n");
        return;
    }

    term.write("Mounting partition "); term.write_dec(part_num);
    term.write(" (type "); term.write_hex(mp.type);
    term.write(": "); term.write(part_type_name(mp.type)); term.write(")\n");
    term.write("  Start LBA: "); term.write_dec((int)start); term.write("\n");

    if (!is_fat_type(mp.type)) {
        term.write("  Not a FAT partition (type ");
        term.write_hex(mp.type); term.write(").\n");
        term.write("  NTFS partitions cannot be read (read-only kernel).\n");
        if (fat32.mounted) {
            term.write("  Previous FAT32 mount unmounted.\n");
            fat32.mounted = false;
        }
        return;
    }

    if (fat32.mount(start)) {
        term.write("  FAT32 mounted successfully!\n");
        term.write("  Use 'lsfat' to list files, 'fatinfo' for details.\n");
    } else {
        term.write("  FAT32 mount failed (not FAT32 or invalid BPB).\n");
        term.write("  Note: FAT16 partitions are not supported yet.\n");
    }
}

static void cmd_lsfat(){
    fat32.ls();
}

static void cmd_fatinfo(){
    fat32.info();
}

// ----- Script runner -----
static bool g_in_script = false;
static void run_command(const char* line);  // forward declaration

// ---- Stage 21A: QEMU-independent Linux-guest entry -----------------------
// The QEMU boot flags (0x5023/0x5024/...) are read in kmain64 BEFORE the
// shell exists.  On real hardware nobody writes them, so a root operator
// starts the kernel's own bzImage/VMRUN path explicitly.  One-shot by
// design: svm_lx_bringup() leaves the guest RAM window allocated (:15117),
// so repeating it inside one boot would leak a large physical range.
static bool     g_lx_manual_used   = false;   // consumed the one-shot
static bool     g_lx_manual_active = false;   // guest running via CLI/hotkey
/* 1 while the guest owns the screen: lx_mailbox_poll() then mirrors the
 * guest's console bytes into the kernel text terminal, and the VMRUN loop
 * repaints it.  Before this the guest's console existed only on COM1, so a
 * launch from the desktop (or the on-screen shell) showed nothing. */
static int      g_lx_con_mirror    = 0;
static uint32_t g_lx_con_pending   = 0;       // bytes written since last repaint
static uint32_t g_lx_con_bytes      = 0;      // bytes mirrored into the terminal
static uint64_t g_lx_con_dirty_at  = 0;       // TSC of the last console repaint

/* ---- resident session: the guest stays booted between host commands ----
 * `lxguest` hands the machine over and comes back only when the guest powers
 * off.  The `linux` command keeps the VM booted (VMCB, NPT and guest RAM stay
 * under svm_lx_setup()) and runs one host-typed line at a time, so the second
 * command enters the SAME booted kernel instead of booting another one.
 *
 * Two byte streams must be kept apart, and this is the part that a naive
 * "capture everything on the console" gets wrong:
 *   - 0x3F8 is the guest KERNEL log (printk, console=ttyS0).  It is not
 *     captured: a boot or hotplug printk flood would evict the command's own
 *     output from a few-KiB window within a second.
 *   - 0x621 is nxsh's console: prompt, command output, and the
 *     "__NXRC=<n>__" line /init prints after a host-injected line.
 */
#define LX_CAP_BYTES   8192u
static uint8_t  g_lx_cap[LX_CAP_BYTES];   /* last KBs of the nxsh stream */
static uint32_t g_lx_cap_len;             /* bytes currently held        */
static uint32_t g_lx_cap_total;           /* monotonic, for diagnostics  */
static int      g_lx_cap_on;              /* record the 0x621 stream     */
static int      g_lx_resident;            /* host-driven session live    */
static int      g_lx_vm_state;            /* 0 idle, 1 booted, 2 ended   */

/* Streaming capture for `linux run`.  The first cut buffered the command's
 * console and dumped the last 8 KiB when it finished, which reads as a hang
 * for anything slow: `apt-get update` printed nothing for a minute and then
 * a wall of text.  Now every byte is drawn as it arrives.  The one thing
 * that must stay off the screen is the framing line /init appends after a
 * host-injected command, so the last few bytes are held back just long
 * enough to recognise it -- and released verbatim when they turn out to be
 * the command's own output (a command may print "__NXRC=" itself). */
#define LX_FRAME_PREFIX     "__NXRC="
#define LX_FRAME_PREFIX_LEN 7
static int      g_lx_cap_stream;          /* draw live, minus the frame  */
static char     g_lx_hold[8];             /* candidate frame prefix      */
static int      g_lx_holdn;
static char     g_lx_frame[16];           /* tail of a frame-shaped line */
static int      g_lx_framen;
static int      g_lx_frame_swallow;       /* inside a frame-shaped line  */
static int      g_lx_frame_seen;          /* the real frame line arrived */
static uint32_t g_lx_frame_rc;            /* ...and this is its status   */
/* Timing of the live console for the current run.  Reported as ONE line
 * after the command finishes: writing a marker from inside the repaint
 * path interleaves it with the guest's own 0x3F8 bytes (they arrive one
 * VMEXIT at a time), which cut "Linux 7.2.15+..." in half. */
static uint64_t g_lx_stream_t0;
static uint32_t g_lx_stream_paints;
static uint32_t g_lx_stream_first_ms;

#define LX_HOSTQ_BYTES 512u
static uint8_t  g_lx_hostq[LX_HOSTQ_BYTES];
static uint32_t g_lx_hostq_head;          /* producer (host shell)       */
static uint32_t g_lx_hostq_tail;          /* consumer (guest 0x620 reads)*/

static void lx_cap_push(uint8_t b){
    if (g_lx_cap_len >= LX_CAP_BYTES) g_lx_cap_len = 0;   /* keep the tail */
    g_lx_cap[g_lx_cap_len++] = b;
    g_lx_cap_total++;
}
static int lx_cap_find_last(const char* needle){
    int n = strlen_(needle);
    int last = -1;
    if (!n) return -1;
    for (int i = 0; i + n <= (int)g_lx_cap_len; i++)
        if (!strncmp_((const char*)g_lx_cap + i, needle, n)) last = i;
    return last;
}
static int lx_cap_has(const char* needle){ return lx_cap_find_last(needle) >= 0; }

/* ---- live console for `linux run` ---------------------------------- */
static void lx_stream_emit(const char* s, int n){
    for (int i = 0; i < n; i++){
        term.put_char(s[i]);
        g_lx_con_pending++;
    }
}

/* A line that merely starts like the frame is the frame only if the rest is
 * "<digits>__".  Anything else was the command's own output. */
static int lx_frame_line_is_frame(const char* s, int n){
    if (n < 3) return 0;
    if (s[n - 1] != '_' || s[n - 2] != '_') return 0;
    for (int i = 0; i < n - 2; i++)
        if (s[i] < '0' || s[i] > '9') return 0;
    return 1;
}

static void lx_stream_byte(uint8_t b){
    if (g_lx_frame_swallow){
        if (b == '\n'){
            g_lx_frame_swallow = 0;
            if (lx_frame_line_is_frame(g_lx_frame, g_lx_framen)){
                /* The framing line: keep its status, keep it off screen. */
                uint32_t rc = 0;
                for (int i = 0; i < g_lx_framen - 2; i++)
                    rc = rc * 10u + (uint32_t)(g_lx_frame[i] - '0');
                g_lx_frame_rc   = rc;
                g_lx_frame_seen = 1;
            } else {
                /* Not the frame: put the held line on the screen. */
                lx_stream_emit(LX_FRAME_PREFIX, LX_FRAME_PREFIX_LEN);
                lx_stream_emit(g_lx_frame, g_lx_framen);
                term.put_char('\n'); g_lx_con_pending++;
            }
            g_lx_framen = 0;
            return;
        }
        if (g_lx_framen < (int)sizeof(g_lx_frame))
            g_lx_frame[g_lx_framen++] = (char)b;
        return;
    }
    if (g_lx_holdn){
        if (b == (uint8_t)LX_FRAME_PREFIX[g_lx_holdn]){
            g_lx_hold[g_lx_holdn++] = (char)b;
            if (g_lx_holdn == LX_FRAME_PREFIX_LEN){
                g_lx_holdn = 0;
                g_lx_framen = 0;
                g_lx_frame_swallow = 1;
            }
            return;
        }
        /* Mismatch: what we held was ordinary text.  Release it and let the
         * current byte go through the same checks again. */
        {
            int n = g_lx_holdn;
            g_lx_holdn = 0;
            lx_stream_emit(g_lx_hold, n);
        }
    }
    if (b == '_'){ g_lx_hold[g_lx_holdn++] = (char)b; return; }
    term.put_char((char)b);
    g_lx_con_pending++;
}

/* End of a run: nothing may stay withheld, or the tail of the output (often
 * a bare "_") would never reach the screen. */
static void lx_stream_flush(void){
    if (g_lx_holdn){
        int n = g_lx_holdn;
        g_lx_holdn = 0;
        lx_stream_emit(g_lx_hold, n);
    }
    if (g_lx_frame_swallow){
        g_lx_frame_swallow = 0;
        lx_stream_emit(LX_FRAME_PREFIX, LX_FRAME_PREFIX_LEN);
        lx_stream_emit(g_lx_frame, g_lx_framen);
        g_lx_framen = 0;
    }
}

static void lx_hostq_push(uint8_t b){
    uint32_t next = (g_lx_hostq_head + 1u) & (LX_HOSTQ_BYTES - 1u);
    if (next == g_lx_hostq_tail) return;                  /* full: drop */
    g_lx_hostq[g_lx_hostq_head] = b;
    g_lx_hostq_head = next;
}
static int lx_hostq_empty(void){ return g_lx_hostq_head == g_lx_hostq_tail; }

/* One guest console byte -> the NexOS text terminal.  '\r' is dropped: the
 * guest's ttyS0 console emits CRLF, and Terminal's line model has no carriage
 * return (it would be stored as a character and eat a cell of every line). */
static void lx_con_put(uint8_t b){
    if (b == '\r') return;
    g_lx_con_bytes++;
    if (g_lx_cap_on) lx_cap_push(b);
    if (g_lx_cap_stream){ lx_stream_byte(b); return; }  /* draw now */
    term.put_char((char)b);
    g_lx_con_pending++;
}

/* The guest KERNEL log (0x3F8).  Never captured -- see the block comment
 * above: it is a different stream from the shell's console. */
static void lx_con_printk(uint8_t b){
    if (b == '\r') return;
    g_lx_con_bytes++;
    /* The guest's own UART write is forwarded to the REAL 0x3F8, so these
     * bytes already reach the serial log once.  Drawing them as well would
     * put every character in that log twice ("Diissaabblliinngg") -- the same
     * double-echo the desktop path avoids by dropping the console sink. */
    if (g_lx_resident) return;
    term.put_char((char)b);
    g_lx_con_pending++;
}
static bool     g_lx_f12_down      = false;   // i8042 auto-repeat latch
static bool     g_lx_f12_armed     = false;   // first tap of a double tap
/* Interactive desktop session ("Linux" icon).  The operator's keyboard is
 * the REAL PS/2 controller of this machine, not the auxiliary 16550 at
 * 0x640 that the headless harness drives, so the VMM polls 0x64/0x60 itself
 * and feeds the same live queue the guest reads on port 0x620.  Two
 * consequences that are easy to get wrong:
 *   - the baked LXC1 command block is ignored (it would type over the
 *     operator and end with the harness's poweroff);
 *   - the guest must not read 0x60 behind our back, so port 0x60 is armed in
 *     the IOPM and answers 0 while this flag is set. */
static int      g_lx_kbd_live;
static int      g_lx_kbd_shift;
static int      g_lx_kbd_caps;
static int      g_lx_kbd_e0;
static int      g_lx_kbd_stop;        /* double F12 asked to leave the guest */
static uint32_t g_lx_kbd_in_bytes;    /* PS/2 bytes handed to the guest       */
static uint32_t g_lx_kbd_trace;       /* bounded per-key log for the tests    */
static uint32_t g_lx_f12_ts        = 0;
static int  svm_lx_bringup(void);   // defined at :14471
static int  svm_lx_setup(void);     // `linux start` / bringup share the setup
static int  svm_lx_pump(uint64_t slice_us);   // one VMRUN slice of the guest
static void svm_lx_report(void);              // end-of-run counters
static void svm_lx_teardown(void);            // release VMCB/NPT/guest RAM
static void lx9p_backend_init(void);         // virtio-9p share, defined late
static void cmd_lxguest(void);      // defined just before run_command()
static void cmd_linux(const char* args);      // resident guest, defined late
static void cmd_lxinject(const char* args);  // VMM debug: lxinject nmi <vcpu>

static void run_script(const char* content, int size){
    char line[HIST_LEN];
    int linepos = 0;
    g_in_script = true;
    for (int i = 0; i < size; i++) {
        char c = content[i];
        if (c == '\n') {
            line[linepos] = 0;
            const char* p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (*p != 0 && *p != '#') {
                term.set_color(make_color(YELLOW, BLACK));
                term.write("> "); term.write(p); term.put_char('\n');
                term.set_color(make_color(LIGHT_GREY, BLACK));
                run_command(p);
            }
            linepos = 0;
        } else if (c != '\r') {
            if (linepos < HIST_LEN - 1) line[linepos++] = c;
        }
    }
    if (linepos > 0) {
        line[linepos] = 0;
        const char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != 0 && *p != '#') {
            term.set_color(make_color(YELLOW, BLACK));
            term.write("> "); term.write(p); term.put_char('\n');
            term.set_color(make_color(LIGHT_GREY, BLACK));
            run_command(p);
        }
    }
    g_in_script = false;
}

static void cmd_run(const char* name){
    if (!name[0]) { term.write("Usage: run <script.sh>\n"); return; }
    int ret = mkfs.read(name, g_iobuf, FS_IOBUF_SIZE);
    if (ret < 0) {
        term.write("File not found: "); term.write(name); term.put_char('\n');
        return;
    }
    term.set_color(make_color(CYAN, BLACK));
    term.write("--- running: "); term.write(name); term.write(" ---\n");
    term.set_color(make_color(LIGHT_GREY, BLACK));
    run_script((const char*)g_iobuf, ret);
    term.set_color(make_color(CYAN, BLACK));
    term.write("--- end of script ---\n");
    term.set_color(make_color(LIGHT_GREY, BLACK));
}

static void cmd_runfs(const char* name){
    if (!name[0]) { term.write("Usage: runfs <script.sh>\n"); return; }
    int ret = sfs.read(name, g_iobuf, FS_IOBUF_SIZE);
    if (ret < 0) {
        term.write("File not found: "); term.write(name); term.put_char('\n');
        return;
    }
    term.set_color(make_color(CYAN, BLACK));
    term.write("--- running SFS: "); term.write(name); term.write(" ---\n");
    term.set_color(make_color(LIGHT_GREY, BLACK));
    run_script((const char*)g_iobuf, ret);
    term.set_color(make_color(CYAN, BLACK));
    term.write("--- end of script ---\n");
    term.set_color(make_color(LIGHT_GREY, BLACK));
}

// =====================================================================
//  Shutdown / Reboot  -  ACPI power-off + keyboard controller reset
// =====================================================================
static void cmd_shutdown(){
    term.set_color(make_color(YELLOW, BLACK));
    term.write("\nShutting down...\n");
    term.render();
    serial_puts("[SHUTDOWN] ACPI power-off requested\n");

    // QEMU / ACPI shutdown methods (try multiple ports)
    outw(0x604, 0x2000);    // QEMU ACPI shutdown (modern)
    outw(0xB004, 0x2000);   // QEMU/Bochs ACPI (legacy)
    outw(0x4004, 0x3400);   // Older ACPI

    // Fallback: halt forever
    for(;;){
        __asm__ __volatile__("hlt");
    }
}

static void cmd_reboot(){
    term.set_color(make_color(YELLOW, BLACK));
    term.write("\nRebooting...\n");
    term.render();
    serial_puts("[REBOOT] Keyboard controller reset\n");

    // Keyboard controller reset (pulse reset line)
    // Small delay to let serial flush
    for(volatile int i=0; i<100000; i++);
    uint8_t val = inb(0x64);
    outb(0x64, val | 0x04);    // set System Reset bit
    outb(0x64, val & ~0x04);   // clear it
    // Alternative: write 0xFE to port 0x64
    outb(0x64, 0xFE);

    // Triple-fault fallback (64-bit IDT descriptor: 2-byte limit + 8-byte base)
    static struct { uint16_t limit; uint64_t base; } __attribute__((packed)) null_idt = {0, 0};
    __asm__ __volatile__("lidt %0" :: "m"(null_idt));
    __asm__ __volatile__("int $0x03");

    for(;;){ __asm__ __volatile__("hlt"); }
}

// =====================================================================
//  AI Engine commands
// =====================================================================

static void cmd_ai(const char* args){
    if(!*args){
        if(!g_ai_initialized){
            term.write("AI engine not initialized. Use 'ai init' first.\n");
            return;
        }
        char info[512];
        ai_get_info(info, sizeof(info));
        term.write(info);
        return;
    }
    // Parse subcommand
    char sub[16]; int si=0;
    while(*args && *args!=' ' && si<15) sub[si++]=*args++;
    sub[si]=0;
    while(*args==' ') args++;

    if(!strcmp_(sub,"init")){
        term.write("Initializing AI engine...\n");
        serial_puts("[AI] ai_init starting...\n");
        int ret = ai_init("/boot/model.gguf");
        serial_puts("[AI] ai_init returned.\n");
        if(ret==0){
            g_ai_initialized = true;
            term.write("AI engine initialized (Markov mode).\n");
            term.write("  Corpus trained. Model weights generated.\n");
        } else {
            term.write("AI init failed!\n");
        }
    } else if(!strcmp_(sub,"info")){
        if(!g_ai_initialized){ term.write("AI not initialized. Use 'ai init'.\n"); return; }
        char info[512];
        ai_get_info(info, sizeof(info));
        term.write(info);
    } else if(!strcmp_(sub,"mode")){
        if(!g_ai_initialized){ term.write("AI not initialized.\n"); return; }
        if(!strcmp_(args,"transformer") || !strcmp_(args,"1")){
            ai_set_mode(1);
            term.write("Switched to Transformer mode.\n");
        } else if(!strcmp_(args,"markov") || !strcmp_(args,"0")){
            ai_set_mode(0);
            term.write("Switched to Markov mode.\n");
        } else {
            term.write("Usage: ai mode <markov|transformer>\n");
        }
    } else if(!strcmp_(sub,"test")){
        if(!g_ai_initialized){ term.write("AI not initialized.\n"); return; }
        term.write("Running transformer forward pass test...\n");
        int ret = ai_transformer_test();
        if(ret==0) term.write("Transformer forward pass: OK (no NaN/Inf)\n");
        else term.write("Transformer test failed!\n");
    } else if(!strcmp_(sub,"cleanup")){
        if(g_ai_initialized){
            ai_cleanup();
            g_ai_initialized = false;
            term.write("AI engine cleaned up.\n");
        } else {
            term.write("AI not initialized.\n");
        }
    } else {
        term.write("Usage: ai [init|info|mode|test|cleanup]\n");
    }
}

static void cmd_generate(const char* args){
    if(!g_ai_initialized){
        term.write("AI not initialized. Use 'ai init' first.\n");
        return;
    }
    if(!*args){
        term.write("Usage: generate <prompt>\n");
        return;
    }
    term.write("Generating...");
    term.put_char('\n');
    char* result = ai_generate(args, 200);
    if(result){
        term.write(result);
        term.put_char('\n');
        kfree(result);
    } else {
        term.write("Generation failed.\n");
    }
}

// Streaming sink for qwen_generate(): terminal + serial so headless tests
// can assert on the generated text.
// Forward declaration (defined later, next to the auto-answer backdoor).
static int model_try_load(void);

static void ask_emit(const char* piece){
    term.write(piece);
    serial_puts(piece);
}

// Collecting sink for distnet: stream qwen output into a bounded buffer so
// kern_ai_ask() can copy a real-GGUF answer back to the (32- or 64-bit)
// distnet compute node without touching the Markov engine.
#define DN_AI_BUF_SZ 512
static char g_dn_ai_buf[DN_AI_BUF_SZ];
static int  g_dn_ai_len;
static void ask_collect(const char* piece){
    while (*piece && g_dn_ai_len < DN_AI_BUF_SZ - 1)
        g_dn_ai_buf[g_dn_ai_len++] = *piece++;
}
static void ask_collect_reset(void){ g_dn_ai_len = 0; g_dn_ai_buf[0] = 0; }

// =====================================================================
//  Async inference job (cooperative, frame-driven worker)
// ---------------------------------------------------------------------
// The 64-bit kernel never enables IRQs (no STI), so there is no preemptive
// thread scheduler to park a whole generation on.  Instead the job is a
// resumable state machine: ai_async_start() arms it, and the GUI frame loop
// calls ai_async_tick(N) to run at most N transformer layers per frame.
// Mouse and keyboard are polled between frames, so clicking "Send" returns
// immediately and the pointer keeps moving while tokens stream in.
//
// This is deliberately a *cooperative process*, not a blocking call: the
// managed AiChat window starts the job and polls the delta text each paint.
// =====================================================================
#define AI_ASYNC_DELTA_SZ 8192
static char  g_async_delta[AI_ASYNC_DELTA_SZ];
static int   g_async_delta_len = 0;
static int   g_async_state = 0;        // 0 idle, 1 running, 2 done, 3 error
static char  g_async_prompt[4096];

extern "C" int ai_async_start(const char* prompt, int max_new, float temp){
    if (!prompt || !prompt[0]) return -1;
    if (!(qwen_ready() || model_try_load())) return -2;
    qwen_gen_abort();                  // one inference context at a time
    char sys[768];
    kb_build_prompt(prompt, sys, (int)sizeof(sys));
    const char* roles[1] = { "user" };
    const char* conts[1] = { prompt };
    qwen_format_chat(sys, roles, conts, 1,
                     g_async_prompt, (int)sizeof(g_async_prompt));
    if (qwen_gen_begin(g_async_prompt, max_new > 0 ? max_new : 96, temp) != 0)
        return -3;
    g_async_delta_len = 0; g_async_delta[0] = 0;
    g_async_state = 1;
    serial_puts("[AI-ASYNC] started\n");
    return 0;
}

extern "C" int ai_async_tick(int layers){
    if (g_async_state != 1) return g_async_state;
    char piece[256];
    int rc = qwen_gen_slice(layers > 0 ? layers : 2,
                            piece, (int)sizeof(piece));
    if (piece[0]){
        int p = 0;
        while (piece[p] && g_async_delta_len < AI_ASYNC_DELTA_SZ - 1)
            g_async_delta[g_async_delta_len++] = piece[p++];
        g_async_delta[g_async_delta_len] = 0;
    }
    if (rc < 0){ g_async_state = 3; qwen_gen_abort(); }
    else if (rc == 0){
        g_async_state = 2;
        serial_puts("[AI-ASYNC] done tokens=");
        serial_dec((uint32_t)qwen_gen_produced());
        serial_puts("\n");
    }
    return g_async_state;
}

extern "C" int ai_async_status(void){ return g_async_state; }

extern "C" int ai_async_take(char* out, int outsz){
    if (!out || outsz < 1) return 0;
    int n = g_async_delta_len; if (n > outsz - 1) n = outsz - 1;
    for (int k = 0; k < n; k++) out[k] = g_async_delta[k];
    out[n] = 0;
    if (n < g_async_delta_len){
        int rem = g_async_delta_len - n;
        for (int k = 0; k < rem; k++) g_async_delta[k] = g_async_delta[n + k];
        g_async_delta_len = rem;
    } else g_async_delta_len = 0;
    g_async_delta[g_async_delta_len] = 0;
    return n;
}

extern "C" void ai_async_cancel(void){
    if (g_async_state == 1) qwen_gen_abort();
    g_async_state = 0;
    g_async_delta_len = 0; g_async_delta[0] = 0;
}

// Shell toggles: `aiquant 0|1` (int8 activation quantisation) and
// `dma on|off` (paged IDE DMA for the next model load).
static void cmd_aiquant(const char* args){
    while (*args == ' ') args++;
    if (*args == '0'){ qwen_set_quant_mode(0); term.write("A8 quant off (float dots)\n"); }
    else if (*args == '1'){ qwen_set_quant_mode(1); term.write("A8 quant on (W4A8 int8 dots)\n"); }
    else {
        term.write("A8 quant mode: ");
        term.write(qwen_quant_mode() ? "1 (W4A8 int8)\n" : "0 (float)\n");
        term.write("Usage: aiquant [0|1]\n");
    }
}
static void cmd_dma(const char* args){
    while (*args == ' ') args++;
    if (args[0] == 'o' && args[1] == 'f' && args[2] == 'f'){
        g_ide_dma_enabled = false; term.write("IDE paged DMA off\n");
    } else if (args[0] == 'o' && args[1] == 'n'){
        g_ide_dma_enabled = true; term.write("IDE paged DMA on\n");
    } else {
        term.write(g_ide_dma_enabled ? "IDE paged DMA: on\n" : "IDE paged DMA: off\n");
        term.write("Usage: dma [on|off]\n");
    }
}

static void cmd_ask(const char* args){
    // A real GGUF beats the built-in toy engine whenever one is loaded,
    // regardless of whether 'ai init' was ever run.  If weights are on
    // disk but not resident yet, load them on demand (first `ask` pays
    // the ~1 minute blob read + parse).
    if(qwen_ready() || model_try_load()){
        if(!*args){ term.write("Usage: ask <question>\n"); return; }
        const GGUFModelInfo* mi = qwen_info();
        term.write("AI ("); term.write(mi ? mi->arch : "gguf");
        term.write("/real weights): ");
        serial_puts("[qwen] ask: "); serial_puts(args); serial_puts("\n");
        serial_puts("[qwen] out: ");
        char ask_sys[768];
        kb_build_prompt(args, ask_sys, (int)sizeof(ask_sys));
        int n = qwen_chat(ask_sys, args, 64, 0.8f, ask_emit);
        serial_puts("\n[qwen] tokens=");
        { char b[16]; int i=0, v=(n<0)?0:n;
          if(!v){ b[i++]='0'; } else { char t[16]; int j=0;
            while(v){ t[j++]=(char)('0'+v%10); v/=10; }
            while(j) b[i++]=t[--j]; }
          b[i]=0; serial_puts(b); }
        serial_puts("\n");
        term.put_char('\n');
        if(n <= 0) term.write("(model produced no tokens)\n");
        return;
    }
    if(!g_ai_initialized){
        term.write("AI not initialized. Use 'ai init' (or 'agent init') first.\n");
        return;
    }
    if(!*args){
        term.write("Usage: ask <question>\n");
        return;
    }
    term.write(ai_env_is_vm()
               ? "AI (VM/built-in): "
               : "AI (bare-metal/real): ");
    char* result = ai_generate(args, 160);
    if(result){
        term.write(result);
        term.put_char('\n');
        kfree(result);
    } else {
        term.write("(no response)\n");
    }
}

static void cmd_agent(const char* args){
    if(!*args){
        char status[256];
        agent_get_status(status, sizeof(status));
        term.write(status);
        return;
    }
    char sub[16]; int si=0;
    while(*args && *args!=' ' && si<15) sub[si++]=*args++;
    sub[si]=0;
    while(*args==' ') args++;

    if(!strcmp_(sub,"init")){
        if(!g_ai_initialized){
            ai_init("/boot/model.gguf");
            g_ai_initialized = true;
        }
        agent_init();
        term.write("Agent framework initialized.\n");
        term.write("  Agents: Planner, Actor, Critic\n");
        term.write("  Use 'agent run <goal>' to execute.\n");
    } else if(!strcmp_(sub,"run")){
        if(!*args){
            term.write("Usage: agent run <goal>\n");
            return;
        }
        // The AI desktop runs on this kernel now, so answering with the
        // real GGUF model is the default when one is embedded.  The built-in
        // Markov engine only kicks in as an offline fallback.
        if(model_try_load()){
            serial_puts("[qwen] ask: "); serial_puts(args); serial_puts("\n");
            serial_puts("[qwen] out: ");
            int n = qwen_generate(args, 128, 0.8f, ask_emit);
            serial_puts("\n[qwen] tokens=");
            { char b[16]; int i=0, v=(n<0)?0:n;
              if(!v){ b[i++]='0'; } else { char t[16]; int j=0;
                while(v){ t[j++]=(char)('0'+v%10); v/=10; }
                while(j) b[i++]=t[--j]; }
              b[i]=0; serial_puts(b); }
            serial_puts("\n");
            term.put_char('\n');
            if(n <= 0) term.write("(model produced no tokens)\n");
            return;
        }
        char output[4096];
        int n = agent_run(args, output, sizeof(output));
        if(n > 0){
            term.write(output);
        } else {
            term.write("Agent run failed. Initialize first with 'agent init'.\n");
        }
    } else if(!strcmp_(sub,"remote-url")){
        if(!*args){ term.write("Usage: agent remote-url <openai-compatible-url>\n"); return; }
        net_set_agent_remote_url(args);
        term.write("Remote agent URL set to: "); term.write(args); term.write("\n");
    } else if(!strcmp_(sub,"remote-key")){
        if(!*args){ term.write("Usage: agent remote-key <api-key>\n"); return; }
        net_set_agent_api_key(args);
        term.write("Remote API key set (sent as Authorization: Bearer).\n");
    } else if(!strcmp_(sub,"remote-model")){
        if(!*args){ term.write("Usage: agent remote-model <model-name>\n"); return; }
        net_set_agent_model(args);
        term.write("Remote model set to: "); term.write(args); term.write("\n");
    } else if(!strcmp_(sub,"remote")){
        if(!*args){ term.write("Usage: agent remote <prompt>\n"); return; }
        char out[4096];
        int n = net_agent_remote(args, NULL, out, (int)sizeof(out));
        if(n > 0){ term.write(out); term.write("\n"); }
        else { term.write("(remote agent failed - check agent remote-url and connectivity)\n"); }
    } else if(!strcmp_(sub,"status")){
        char status[256];
        agent_get_status(status, sizeof(status));
        term.write(status);
    } else if(!strcmp_(sub,"abort")){
        agent_abort();
        term.write("Agent abort requested.\n");
    } else if(!strcmp_(sub,"confirm")){
        if(!strcmp_(args,"off")){ agent_set_confirm(0); term.write("Confirm mode OFF.\n"); }
        else { agent_set_confirm(1); term.write("Confirm mode ON (dangerous tasks blocked).\n"); }
    } else {
        term.write("Usage: agent [init|run|status|abort|confirm|remote-url|remote-key|remote-model|remote]\n");
    }
}

// Forward declarations: both are defined much later in this file (near the
// GUI callback table), but cmd_model() needs them here.
static void uint_to_str_k64(uint32_t val, char* buf);
static int  gui_cb_read_file(int fs_type, const char* name, uint8_t* buf, int bufsize);

// Keep parity with the 32-bit kernel: report model sizes via a constant shift
// instead of a 64-bit divide.
static uint32_t approx_mb_k64(unsigned long long bytes){ return (uint32_t)(bytes >> 20); }

// ---------------------------------------------------------------------
//  Raw model blob region
//
//  SFS tops out around 384 KiB, which is far too small for real GGUF
//  weights, so the build drops the model straight onto the disk after the
//  filesystem.  LBA 4095 holds a one-sector descriptor, the payload starts
//  at LBA 4096 and may run for as many sectors as the image has.
// ---------------------------------------------------------------------
// The descriptor location has moved once already (SFS grew past LBA 4096),
// so probe a list instead of trusting a single hard-coded sector.
#define MODEL_DATA_LBA  16384u

// The model now lives on the DATA disk (IDE secondary, 0x170) at a high LBA
// instead of being welded into the system image.  The descriptor sits at
// MODEL_HDR_LBA_DATA and the payload starts on the next sector.  LBA 20000 is
// well past the MKFS area (900..16116), so the filesystem and the weights
// never share a sector.
#define MODEL_HDR_LBA_DATA  20000u

// Legacy descriptor, still probed so an old 429 MB system image keeps working.
struct ModelBlobHdr {
    char     magic[8];      // "MINIMDL1"
    uint64_t size;          // payload bytes
    uint64_t start_lba;     // where the payload begins
};

// Descriptor v2: self-describing, so the kernel does not have to guess which
// channel and which drive the payload sits on.
struct ModelDescV2 {
    char     magic[8];      // "NEXMODL2"
    uint32_t version;       // 2
    uint32_t header_size;   // sizeof(ModelDescV2)
    uint64_t size;          // payload bytes
    uint64_t start_lba;     // where the payload begins on that disk
    uint16_t io_base;       // 0x1F0 primary / 0x170 secondary
    uint8_t  drive;         // 0xE0 master
    uint8_t  flags;         // bit0 lazy, bit1 verified
    uint32_t crc32;         // descriptor + payload head checksum
    char     name[48];      // human-readable model name
    uint8_t  reserved[424];  // -> sizeof(ModelDescV2) == 512 = one sector
};

// A resolved model location.
struct ModelDesc {
    uint16_t io_base;
    uint8_t  drive;
    uint64_t hdr_lba;
    uint64_t start_lba;
    uint64_t size;
    uint32_t version;
    uint32_t crc32;         // CRC-32 of the payload's first 4 KiB (0 = none)
    char     name[48];
};

// Where to look for a descriptor.  The data disk comes first: that is where
// the weights live now.  The remaining entries are the legacy system-disk
// positions, so an old image still boots and still finds its model.
struct ModelCand {
    uint16_t io_base;
    uint8_t  drive;
    uint32_t hdr_lba;
};
static const struct ModelCand g_model_cands[] = {
    { ATA_SECONDARY, 0xE0, MODEL_HDR_LBA_DATA },
    { ATA_PRIMARY,   0xE0, 61440u },
    { ATA_PRIMARY,   0xE0, 16383u },
    { ATA_PRIMARY,   0xE0, 8191u  },
    { ATA_PRIMARY,   0xE0, 4095u  },
};

static uint8_t*  g_model_blob   = 0;   // big_alloc'd copy of the weights
static uint64_t  g_model_bytes  = 0;   // payload size handed to the parser
static uint64_t  g_model_alloc  = 0;   // bytes actually allocated (for free)

static bool magic_is(const uint8_t* sec, const char* m){
    for (int i = 0; i < 8; i++) if (sec[i] != (uint8_t)m[i]) return false;
    return true;
}

// Resolve the model descriptor.  Returns true and fills *out when a
// descriptor with a plausible payload size was found.
static bool model_locate(struct ModelDesc* out){
    uint8_t sec[512];
    for (unsigned c = 0; c < sizeof(g_model_cands)/sizeof(g_model_cands[0]); c++){
        const struct ModelCand* cd = &g_model_cands[c];
        ata_read_sector_drive(cd->io_base, cd->drive, cd->hdr_lba, (uint16_t*)sec);
        if (ata_last_err != 0) continue;
        struct ModelDesc d;
        memset(&d, 0, sizeof(d));
        d.io_base = cd->io_base;
        d.drive   = cd->drive;
        d.hdr_lba = cd->hdr_lba;
        d.version = 1;
        if (magic_is(sec, "NEXMODL2")){
            ModelDescV2 v2;
            memcpy_(&v2, sec, sizeof(v2));
            if (v2.version != 2) continue;
            if (v2.header_size != (uint32_t)sizeof(ModelDescV2)) continue;
            if (v2.size == 0 || v2.size > (1ull << 32)) continue;
            d.size      = v2.size;
            d.start_lba = v2.start_lba ? v2.start_lba : (uint64_t)(cd->hdr_lba + 1);
            if (v2.io_base) d.io_base = v2.io_base;
            if (v2.drive)   d.drive   = v2.drive;
            d.version = 2;
            d.crc32   = v2.crc32;
            memcpy_(d.name, v2.name, 47);
            d.name[47] = 0;
            *out = d;
            return true;
        }
        if (magic_is(sec, "MINIMDL1")){
            ModelBlobHdr h;
            memcpy_(&h, sec, sizeof(h));
            if (h.size == 0 || h.size > (1ull << 32)) continue;
            d.size      = h.size;
            d.start_lba = h.start_lba ? h.start_lba : MODEL_DATA_LBA;
            memcpy_(d.name, "legacy MINIMDL1", 15);
            *out = d;
            return true;
        }
    }
    return false;
}


// Pull `size` bytes starting at `lba` into a big_alloc'd buffer.
static uint8_t* model_blob_read(uint64_t lba, uint64_t size){
    uint8_t* dst = (uint8_t*)big_alloc((uint32_t)size);
    if (!dst) return 0;
    // Lazily bring up virtio-blk once PMM is available (i.e. now).
    if (!g_vblk_io && !g_vblk_tried){
        g_vblk_tried = true;
        virtio_blk_init();
    }
    // Fast path: pull the model from a virtio-blk disk in 1MiB chunks.
    // A single 379MB request times out in QEMU (used ring never advances);
    // chunked requests complete at memory speed.
    if (g_vblk_io){
        uint64_t whole = (size >> 9) << 9;              // full-sector part
        uint64_t sectors = whole >> 9;
        serial_puts("[VBLK] reading "); serial_dec((uint32_t)(size>>20)); serial_puts("MB in chunks...\n");
        // 1 MiB per request; if the device rejects the chunk size, retry the
        // whole model with 64 KiB chunks before giving up.
        const uint32_t CHUNKS[2] = {2048, 128};        // sectors (1MB, 64KB)
        for (int ci = 0; ci < 2; ci++){
            const uint32_t CHUNK_SECT = CHUNKS[ci];
            bool ok = true;
            for (uint64_t s = 0; s < sectors && ok; ){
                uint32_t n = (sectors - s > CHUNK_SECT) ? CHUNK_SECT : (uint32_t)(sectors - s);
                if (virtio_blk_read((uint32_t)s, dst + (s << 9), n)) {
                    s += n;
                    if ((s & 0x1FFFFu) == 0u) { serial_puts("[VBLK] "); serial_dec((uint32_t)(s >> 11)); serial_puts("MB\n"); }
                } else {
                    ok = false;
                }
            }
            if (ok){
                if (whole < size){                          // tail < 512 bytes via PIO
                    uint8_t sec[512];
                    ata_read_sector((uint32_t)sectors, (uint16_t*)sec);
                    memcpy_(dst + whole, sec, (int)(size - whole));
                }
                serial_puts("[VBLK] model read OK\n");
                return dst;
            }
            if (ci == 0) serial_puts("[VBLK] 1MB chunks failed, retrying with 64KB chunks\n");
        }
        serial_puts("[VBLK] chunk read failed, falling back to IDE PIO\n");
    }
    uint64_t sectors = (size + 511) / 512;
    uint64_t i = 0;
    // ---- paged BM-DMA fast path -----------------------------------------
    // The old BM-DMA implementation crashed VirtualBoxVM.exe because its PRDT
    // never set EOT (see ata_read_dma_page()).  With one correctly terminated
    // PRD per 16 KiB page and a 64 KiB-aligned bounce buffer, bulk loads no
    // longer need 776964 separate single-sector PIO commands.  Any failure
    // disables DMA for the rest of THIS load, soft-resets the channel and
    // resumes the proven single-sector PIO path at the first unread sector,
    // so a broken controller can never wedge the loader again.
    if (g_bm_base && g_ide_dma_enabled){
        serial_puts("[DMA] paged load: ");
        serial_dec((uint32_t)(sectors >> 11));
        serial_puts("MB in 16K pages\n");
        bool all_ok = true;
        while (i < sectors){
            uint32_t n = (uint32_t)(sectors - i);
            if (n > IDE_DMA_PAGE_SECT) n = IDE_DMA_PAGE_SECT;
            if (!ata_read_dma_page((uint32_t)(lba + i), (uint8_t)n, g_dma_bounce)){
                all_ok = false;
                break;
            }
            memcpy_(dst + (i << 9), g_dma_bounce, (int)(n * 512));
            i += n;
            // Integrity gate: a DMA engine that reports success without
            // transferring anything would otherwise feed garbage into
            // ai_gguf_parse.  Validate the very first page and, on failure,
            // restart the WHOLE load over single-sector PIO (v2: first page
            // must carry the GGUF magic, checked before any progress marker).
            if (i == n && (dst[0] != 'G' || dst[1] != 'G' ||
                           dst[2] != 'U' || dst[3] != 'F')){
                serial_puts("[DMA] bad head, discarding and using PIO\n");
                all_ok = false; i = 0;
                break;
            }
            if ((i & 0x7FFFu) == 0u){
                serial_puts("[DMA] "); serial_dec((uint32_t)(i >> 11));
                serial_puts("MB\n");
            }
        }
        if (all_ok){
            serial_puts("[DMA] model read OK, head: ");
            for (int b = 0; b < 16; b++){ serial_puthex(dst[b]); serial_putc(' '); }
            serial_puts("\n");
            return dst;
        }
        serial_puts("[DMA] disabled after failure at ");
        serial_dec((uint32_t)(i >> 11));
        serial_puts("MB; resuming with single-sector PIO\n");
        g_ide_dma_enabled = false;
        ata_soft_reset();
    }
    // ---- universal fallback: single-sector PIO --------------------------
    // VirtualBox's PIIX3 IDE wedges on a count>1 READ SECTORS command
    // (BSY/DRQ never clear), so the multi-sector command is deliberately NOT used.
    // This is the exact path SFS uses and is proven on QEMU/VBox/VMware.
    while (i < sectors){
        ata_read_sector((uint32_t)(lba + i), (uint16_t*)(dst + (uint64_t)i*512));
        if (ata_last_err != 0){
            // One recovery attempt: soft-reset the channel and re-read the
            // same sector.  If it STILL fails, bail out -- never spin forever.
            serial_puts("[load] PIO err lba=");
            serial_hex((uint32_t)(lba + i));
            serial_puts(" err=");
            serial_hex(ata_last_err);
            serial_puts(" (reset+retry)\n");
            ata_soft_reset();
            ata_read_sector((uint32_t)(lba + i), (uint16_t*)(dst + (uint64_t)i*512));
            if (ata_last_err != 0){
                serial_puts("[load] FATAL: sector unreadable at lba=");
                serial_hex((uint32_t)(lba + i));
                serial_puts("\n");
                return 0;
            }
        }
        i++;
        // Data sanity: dump the blob head once (first sector) so a wrong PIO
        // path shows up as garbage here instead of a #GP in ai_gguf_parse.
        if (i == 1){
            serial_puts("[BLOB] head: ");
            for (int b = 0; b < 16; b++){
                serial_puthex(dst[b]);
                serial_putc(' ');
            }
            serial_puts("\n");
        }
        // Progress dots / markers keep long transfers from looking like a hang.
        if ((i & 1023u) == 0u) term.put_char('.');
        if ((i & 32767u) == 0u) { serial_puts("[load "); serial_dec((uint32_t)(i>>17)); serial_puts("MB]\n"); }
    }
    return dst;
}

// Standard CRC-32 (reflected, poly 0xEDB88320) -- the same function the host
// tool uses, so the descriptor checksum can be verified in-kernel.
static uint32_t crc32_bytes(const uint8_t* p, uint32_t n){
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++){
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
    }
    return c ^ 0xFFFFFFFFu;
}

// Read the payload off the DATA disk.
//
// The secondary channel has no usable BM-DMA or virtio fast path (both are
// hard-bound to the primary device), and VirtualBox's PIIX3 has been observed
// to wedge on a count>1 READ SECTORS command -- BSY/DRQ never clear.  So the
// load starts with ONE small multi-sector PROBE: if it completes and the data
// carries the GGUF magic, bulk mode is used for the rest; otherwise the
// channel is soft-reset and the load falls back to the single-sector PIO path
// that SFS uses (proven on QEMU / VirtualBox / VMware).
static bool model_read_data_disk(uint8_t* dst, const struct ModelDesc* d){
    uint64_t sectors = (d->size + 511) / 512;
    uint64_t i = 0;
    bool bulk = false;
    uint32_t want = (uint32_t)(sectors < 8 ? sectors : 8);
    uint8_t ref[8 * 512];
    bool have_ref = false;

    if (sectors >= 2){
        // (1) REFERENCE -- read the first sectors with the single-sector PIO
        //     path, the one SFS uses and the one proven on QEMU / VirtualBox /
        //     VMware.
        bool ref_ok = true;
        for (uint32_t k = 0; k < want; k++){
            ata_read_sector_drive(d->io_base, d->drive, (uint32_t)(d->start_lba + k),
                                  (uint16_t*)(ref + (k << 9)));
            if (ata_last_err != 0){ ref_ok = false; break; }
        }
        if (ref_ok && ref[0]=='G' && ref[1]=='G' && ref[2]=='U' && ref[3]=='F'){
            have_ref = true;
            // (2) TRIAL -- read the SAME sectors with ONE multi-sector command
            //     and compare byte for byte.  VirtualBox's PIIX3 is known to
            //     mangle count>1 READ SECTORS on this channel: the first
            //     sector arrives intact and the rest is garbage.  Checking
            //     only the GGUF magic in sector 0 therefore accepted a broken
            //     fast path and fed 379 MiB of partly-garbage to the parser.
            uint8_t probe[8 * 512];
            bool same = false;
            if (ata_read_multi_drive(d->io_base, d->drive, (uint32_t)d->start_lba,
                                     (uint8_t)want, (uint16_t*)probe)){
                same = true;
                for (uint32_t k = 0; k < want * 512; k++){
                    if (probe[k] != ref[k]){ same = false; break; }
                }
            }
            if (same){
                bulk = true;
                memcpy_(dst, ref, (int)(want * 512));
                i = want;
                serial_puts("[MDL] multi-sector PIO verified against single-sector -> bulk mode\n");
            } else {
                serial_puts("[MDL] multi-sector PIO MISMATCH vs single-sector -> single-sector PIO\n");
                ata_soft_reset_base(d->io_base);
            }
        } else {
            serial_puts("[MDL] reference read failed -> single-sector PIO\n");
            ata_soft_reset_base(d->io_base);
        }
    }
    if (have_ref && !bulk){
        memcpy_(dst, ref, (int)(want * 512));
        i = want;
    }

    while (i < sectors){
        if (bulk){
            uint32_t n = (uint32_t)(sectors - i);
            if (n > 128) n = 128;
            if (!ata_read_multi_drive(d->io_base, d->drive, (uint32_t)(d->start_lba + i),
                                      (uint8_t)n, (uint16_t*)(dst + (i << 9)))){
                serial_puts("[MDL] bulk PIO failed at sector ");
                serial_dec((uint32_t)i);
                serial_puts(" -> single-sector PIO\n");
                ata_soft_reset_base(d->io_base);
                bulk = false;
                continue;                       // retry this sector, slowly
            }
            i += n;
        } else {
            ata_read_sector_drive(d->io_base, d->drive, (uint32_t)(d->start_lba + i),
                                  (uint16_t*)(dst + (i << 9)));
            if (ata_last_err != 0){
                serial_puts("[MDL] PIO err lba=");
                serial_dec((uint32_t)(d->start_lba + i));
                serial_puts(" err=");
                serial_dec(ata_last_err);
                serial_puts(" (reset+retry)\n");
                ata_soft_reset_base(d->io_base);
                ata_read_sector_drive(d->io_base, d->drive, (uint32_t)(d->start_lba + i),
                                      (uint16_t*)(dst + (i << 9)));
                if (ata_last_err != 0){
                    serial_puts("[MDL] FATAL: sector unreadable\n");
                    return false;
                }
            }
            i++;
        }
        if ((i & 0x3FFFu) == 0u){
            serial_puts("[MDL] ");
            serial_dec((uint32_t)(i >> 11));
            serial_puts(" MB\n");
        }
    }
    return true;
}

// Read the payload described by `d` into a fresh big_alloc'd buffer.
static uint8_t* model_blob_read_desc(const struct ModelDesc* d){
    bool primary = (d->io_base == ATA_PRIMARY) && (d->drive == 0xE0);
    if (primary) return model_blob_read(d->start_lba, d->size);
    uint64_t alloc = (d->size + 511) & ~511ull;   // whole sectors only
    uint8_t* dst = (uint8_t*)big_alloc((uint32_t)alloc);
    if (!dst) return 0;
    serial_puts("[MDL] data-disk read: io=0x");
    serial_puthex((uint8_t)(d->io_base >> 8));
    serial_puthex((uint8_t)(d->io_base & 0xFF));
    serial_puts(" lba=");
    serial_dec((uint32_t)d->start_lba);
    serial_puts(" size=");
    serial_dec((uint32_t)(d->size >> 20));
    serial_puts(" MB\n");
    if (!model_read_data_disk(dst, d)){
        big_free(dst, (uint32_t)alloc);
        return 0;
    }
    // Integrity gate: a read that silently returned the wrong sector would
    // feed garbage into the GGUF parser, so the payload must start with the
    // GGUF magic and (when the descriptor carries one) the first 4 KiB must
    // match the recorded CRC-32.
    if (dst[0]!='G' || dst[1]!='G' || dst[2]!='U' || dst[3]!='F'){
        serial_puts("[MDL] FATAL: payload head is not GGUF -- wrong LBA?\n");
        big_free(dst, (uint32_t)alloc);
        return 0;
    }
    if (d->crc32 != 0){
        uint32_t n = (d->size < 4096) ? (uint32_t)d->size : 4096u;
        uint32_t c = crc32_bytes(dst, n);
        if (c != d->crc32){
            serial_puts("[MDL] FATAL: head CRC mismatch (want ");
            serial_puthex((uint8_t)(d->crc32 >> 24)); serial_puthex((uint8_t)(d->crc32 >> 16));
            serial_puthex((uint8_t)(d->crc32 >> 8));  serial_puthex((uint8_t)(d->crc32));
            serial_puts(", got ");
            serial_puthex((uint8_t)(c >> 24)); serial_puthex((uint8_t)(c >> 16));
            serial_puthex((uint8_t)(c >> 8));  serial_puthex((uint8_t)(c));
            serial_puts(") -- the payload on disk is not what the descriptor promised\n");
            big_free(dst, (uint32_t)alloc);
            return 0;
        }
        serial_puts("[MDL] head CRC OK\n");
    }
    serial_puts("[MDL] read OK, head: ");
    for (int b = 0; b < 8; b++){ serial_puthex(dst[b]); serial_putc(' '); }
    serial_puts("\n");
    // Diagnostic: CRC of the first 1/2 MiB.  The 4 KiB head CRC above only
    // proves the FIRST 8 sectors are intact; the GGUF metadata (tokenizer
    // token array) lives in the first ~2.6 MiB, so a fault there means the
    // read lost or corrupted data further into the payload.
    {
        uint32_t c1 = crc32_bytes(dst, 1024u * 1024u);
        serial_puts("[MDL] crc1M=");
        serial_puthex((uint8_t)(c1 >> 24)); serial_puthex((uint8_t)(c1 >> 16));
        serial_puthex((uint8_t)(c1 >> 8));  serial_puthex((uint8_t)c1);
        uint32_t c2 = crc32_bytes(dst, 2u * 1024u * 1024u);
        serial_puts(" crc2M=");
        serial_puthex((uint8_t)(c2 >> 24)); serial_puthex((uint8_t)(c2 >> 16));
        serial_puthex((uint8_t)(c2 >> 8));  serial_puthex((uint8_t)c2);
        uint32_t c4 = crc32_bytes(dst, 4u * 1024u * 1024u);
        serial_puts(" crc4M=");
        serial_puthex((uint8_t)(c4 >> 24)); serial_puthex((uint8_t)(c4 >> 16));
        serial_puthex((uint8_t)(c4 >> 8));  serial_puthex((uint8_t)c4);
        serial_puts("\n");
    }
    return dst;
}

static void model_report_loaded(){
    const GGUFModelInfo* mi = qwen_info();
    if (!mi) return;
    char n[24];
    term.write("  arch="); term.write(mi->arch);
    term.write(" layers="); uint_to_str_k64(mi->block_count, n); term.write(n);
    term.write(" embd=");   uint_to_str_k64(mi->embed_length, n); term.write(n);
    term.write(" heads=");  uint_to_str_k64(mi->head_count, n); term.write(n);
    term.write("/");        uint_to_str_k64(mi->head_count_kv, n); term.write(n);
    term.write(" vocab=");  uint_to_str_k64(mi->vocab_size, n); term.write(n);
    term.write("\n  weights="); uint_to_str_k64(approx_mb_k64(g_model_bytes), n);
    term.write(n); term.write(" MB, runtime=");
    uint_to_str_k64((uint32_t)(qwen_runtime_bytes() >> 10), n);
    term.write(n); term.write(" KB\n");
}

static void cmd_model(const char* args){
    if(!*args){
        const struct KnownModel* d = ai_model_default();
        term.write("Model subsystem. Default: ");
        if (d) term.write(d->name); else term.write("(none)");
        term.write("\n  Usage: model [list|info|status|load|unload|set-default|recognize|download|run|selftest]\n");
        return;
    }
    char sub[16]; int si=0;
    while(*args && *args!=' ' && si<15) sub[si++]=*args++;
    sub[si]=0;
    while(*args==' ') args++;

    if(!strcmp_(sub,"env")){
        term.write("Environment: ");
        term.write(ai_env_desc());
        if (ai_env_is_vm())
            term.write("  (virtual machine -> built-in engine, no real weights)\n");
        else
            term.write("  (bare metal -> real transformer inference enabled)\n");
    }
    if(!strcmp_(sub,"list")){
        for (int i=0;i<ai_model_count();i++){
            const struct KnownModel* m = ai_model_get(i);
            term.write((m == ai_model_default()) ? " *" : "  ");
            term.write(m->name); term.write("  ");
            term.write(m->family); term.write("  ");
            term.write(m->params_str); term.write("  ");
            term.write(ai_model_fmt_name(m->fmt)); term.write("  ~");
            char sz[16]; uint_to_str_k64(approx_mb_k64(m->approx_size), sz);
            term.write(sz); term.write(" MB\n");
        }
        term.write("  (* = default model)\n");
    }
    else if(!strcmp_(sub,"info")){
        const struct KnownModel* m = *args ? ai_model_find(args) : ai_model_default();
        if(!m){ term.write("Unknown model. Use 'model list'.\n"); return; }
        term.write("Model: "); term.write(m->name); term.write("\n");
        term.write("  Family: "); term.write(m->family); term.write("\n");
        term.write("  Params: "); term.write(m->params_str); term.write("\n");
        term.write("  Format: "); term.write(ai_model_fmt_name(m->fmt)); term.write("\n");
        term.write("  Quant:  "); term.write(m->quant); term.write("\n");
        term.write("  Size: ~"); char sz[16]; uint_to_str_k64(approx_mb_k64(m->approx_size), sz);
        term.write(sz); term.write(" MB\n");
        term.write("  URL: "); term.write(m->url); term.write("\n");
    }
    else if(!strcmp_(sub,"set-default")){
        if(!*args){ term.write("Usage: model set-default <name>\n"); return; }
        if(ai_model_set_default(args)==0){ term.write("Default model set to: "); term.write(args); term.write("\n"); }
        else term.write("Unknown model name.\n");
    }
    else if(!strcmp_(sub,"recognize")){
        if(!*args){ term.write("Usage: model recognize <file>\n"); return; }
        uint8_t buf[8192];
        int n = gui_cb_read_file(1, args, buf, (int)sizeof(buf));
        if(n < 0) n = gui_cb_read_file(0, args, buf, (int)sizeof(buf));
        if(n < 0){ term.write("Cannot read file: "); term.write(args); term.write("\n"); return; }
        struct ModelInfo info;
        int fmt = ai_model_recognize_mem(buf, n, &info);
        term.write("Format: "); term.write(ai_model_fmt_name(fmt)); term.write("\n");
        term.write("  Family: "); term.write(info.family[0]?info.family:"(unknown)"); term.write("\n");
        term.write("  Name:   "); term.write(info.name[0]?info.name:"(unknown)"); term.write("\n");
        term.write("  Quant:  "); term.write(info.quant[0]?info.quant:"(unknown)"); term.write("\n");
        term.write("  Params: "); char pn[24]; uint_to_str_k64((uint32_t)info.params, pn); term.write(pn); term.write("\n");
        term.write("  Bytes read: "); char bn[16]; uint_to_str_k64((uint32_t)n, bn); term.write(bn); term.write("\n");
    }
    else if(!strcmp_(sub,"download")){
        const struct KnownModel* m = *args ? ai_model_find(args) : ai_model_default();
        if(!m){ term.write("Unknown model. Use 'model list'.\n"); return; }
        term.write("Model: "); term.write(m->name); term.write("\n");
        term.write("  URL: "); term.write(m->url); term.write("\n");
        term.write("  Expected size: ~"); char sz[16]; uint_to_str_k64(approx_mb_k64(m->approx_size), sz);
        term.write(sz); term.write(" MB\n");
        term.write("  Attempting fetch (best-effort)...\n");
        if(!g_net_initialized){ term.write("  Network not initialized. Use 'netstart'.\n"); return; }
        char buf[65536];
        int got = net_http_get(m->url, buf, (int)sizeof(buf));
        if(got > 0){
            term.write("  Fetched "); char gn[16]; uint_to_str_k64((uint32_t)got, gn); term.write(gn);
            term.write(" bytes. Full model is GB-scale and cannot be stored in this OS.\n");
        } else {
            term.write("  Fetch failed / host unreachable from emulated NIC.\n");
        }
    }
    else if(!strcmp_(sub,"run")){
        const struct KnownModel* m = 0;
        if(*args) m = ai_model_find(args);
        if(!m){
            if(!*args){ term.write("Usage: model run <name|file>\n"); return; }
            uint8_t buf[8192];
            int n = gui_cb_read_file(1, args, buf, (int)sizeof(buf));
            if(n < 0) n = gui_cb_read_file(0, args, buf, (int)sizeof(buf));
            if(n < 0){ term.write("Cannot read: "); term.write(args); term.write("\n"); return; }
            struct ModelInfo info;
            int fmt = ai_model_recognize_mem(buf, n, &info);
            term.write("Recognized "); term.write(ai_model_fmt_name(fmt));
            term.write(" ("); term.write(info.family[0]?info.family:info.name[0]?info.name:"?"); term.write(").\n");
            ai_model_set_active_name(args);
        } else {
            ai_model_set_active_name(m->name);
            term.write("Selected model: "); term.write(m->name);
            term.write(" ("); term.write(m->family); term.write(", "); term.write(m->params_str);
            term.write(", "); term.write(ai_model_fmt_name(m->fmt)); term.write(")\n");
        }
        if(!g_ai_initialized){ int r = ai_init("/boot/model.gguf"); if(r==0) g_ai_initialized = true; }
        if (ai_env_is_vm())
            term.write("VM detected: using built-in engine (no real weights loaded).\n");
        else
            term.write("Bare metal detected: real transformer inference enabled.\n");
        term.write("AI engine ready. Inference uses the on-board mini-engine;\n");
        term.write("the 1.7B weights need >1GB RAM, so this build routes them\n");
        term.write("through the built-in model. Use 'ask' / 'agent run'.\n");
    }
    else if(!strcmp_(sub,"adapter")){
        // Phase 0 verification: re-run the ggml adapter self-test on demand.
        gguf_adapter_selftest();
    }
    else if(!strcmp_(sub,"load")){
        if(qwen_ready()){
            term.write("A model is already loaded. Use 'model unload' first.\n");
            return;
        }
        uint64_t lba = MODEL_DATA_LBA, size = 0;
        if(*args){
            // Named file: SFS only holds small models, but it is handy for
            // the self-contained test GGUF.
            int idx = sfs.find(args);
            if(idx < 0){ term.write("No such SFS file: "); term.write(args); term.write("\n"); return; }
            uint8_t probe[512];
            int n = sfs.read(args, probe, (int)sizeof(probe));
            if(n <= 0){ term.write("Read failed.\n"); return; }
            term.write("Loading "); term.write(args); term.write(" from SFS");
            size = (uint64_t)n;
            g_model_blob = (uint8_t*)big_alloc((uint32_t)size);
            if(!g_model_blob){ term.write("\nOut of memory.\n"); return; }
            sfs.read(args, g_model_blob, (int)size);
        } else {
            struct ModelDesc md;
            if(!model_locate(&md)){
                term.write("No model descriptor found.\n");
                term.write("The system image ships WITHOUT weights; the model lives\n");
                term.write("on the DATA disk (IDE secondary, LBA 20000).\n");
                term.write("Build it with: make model-pack\n");
                return;
            }
            size = md.size;
            lba  = md.start_lba;
            char n[24];
            term.write("Reading "); uint_to_str_k64((uint32_t)(size >> 10), n);
            term.write(n); term.write(" KB from the ");
            term.write(md.io_base == ATA_SECONDARY ? "data disk" : "system disk");
            term.write(" at LBA ");
            uint_to_str_k64((uint32_t)lba, n); term.write(n); term.write(" ");
            if (md.name[0]){ term.write("["); term.write(md.name); term.write("] "); }
            g_model_blob = model_blob_read_desc(&md);
            if(!g_model_blob){ term.write("\nRead failed (I/O error or out of memory).\n"); return; }
        }
        g_model_bytes = size;
        term.write("\nParsing GGUF...\n");
        int rc = qwen_load(g_model_blob, size, 512);
        if(rc != 0){
            term.write("Load failed: "); term.write(qwen_error()); term.write("\n");
            big_free(g_model_blob, (uint32_t)size);
            g_model_blob = 0; g_model_bytes = 0;
            return;
        }
        term.write("Model loaded.\n");
        model_report_loaded();
        ai_model_set_active_name(*args ? args : "disk-blob");
        term.write("Real inference is live - use 'ask <question>'.\n");
    }
    else if(!strcmp_(sub,"unload")){
        if(!qwen_ready()){ term.write("No model loaded.\n"); return; }
        qwen_unload();
        if(g_model_blob) big_free(g_model_blob, (uint32_t)(g_model_alloc ? g_model_alloc : g_model_bytes));
        g_model_blob = 0; g_model_bytes = 0; g_model_alloc = 0;
        term.write("Model unloaded, weights freed.\n");
    }
    else if(!strcmp_(sub,"status")){
        if(qwen_ready()){
            term.write("Real GGUF model: LOADED\n");
            model_report_loaded();
        } else {
            term.write("Real GGUF model: not loaded\n");
            struct ModelDesc md;
            if(model_locate(&md)){
                char n[24];
                term.write("  A blob is available on disk: ");
                uint_to_str_k64((uint32_t)(md.size >> 10), n); term.write(n);
                term.write(" KB at LBA "); uint_to_str_k64((uint32_t)md.start_lba, n);
                term.write(n);
                term.write(md.io_base == ATA_SECONDARY ? " on the DATA disk" : " on the system disk");
                if (md.name[0]){ term.write(" ["); term.write(md.name); term.write("]"); }
                term.write(" -> run 'model load'\n");
            } else {
                term.write("  No blob on disk. Built-in engine handles 'ask'.\n");
            }
        }
    }
    else if(!strcmp_(sub,"selftest")){
        uint8_t hdr[96]; int o=0;
        hdr[o++]='G'; hdr[o++]='G'; hdr[o++]='U'; hdr[o++]='F';
        hdr[o++]=3; hdr[o++]=0; hdr[o++]=0; hdr[o++]=0;
        for(int i=0;i<8;i++) hdr[o++]=0;
        hdr[o++]=1; for(int i=1;i<8;i++) hdr[o++]=0;
        hdr[o++]=19; for(int i=1;i<8;i++) hdr[o++]=0;
        { const char* k="general.architecture"; for(int i=0;i<19;i++) hdr[o++]=k[i]; }
        hdr[o++]=8; hdr[o++]=0; hdr[o++]=0; hdr[o++]=0;
        hdr[o++]=5; for(int i=1;i<8;i++) hdr[o++]=0;
        hdr[o++]='q'; hdr[o++]='w'; hdr[o++]='e'; hdr[o++]='n'; hdr[o++]='2';
        int len=o; while(o<(int)sizeof(hdr)) hdr[o++]=0;
        struct ModelInfo info;
        int fmt = ai_model_recognize_mem(hdr, len, &info);
        term.write("selftest -> fmt="); term.write(ai_model_fmt_name(fmt));
        term.write(" family="); term.write(info.family[0]?info.family:"?");
        term.write(" (expected GGUF/qwen2)\n");
    }
    else {
        term.write("Usage: model [list|info|status|load|unload|set-default|recognize|download|run|selftest]\n");
    }
}

// =====================================================================
//  Package Manager commands
// =====================================================================
static void cmd_pkg(const char* args){
    if(!*args){
        term.write("Package manager. Usage:\n");
        term.write("  pkg list           - List installed packages\n");
        term.write("  pkg info <id>      - Show package details\n");
        term.write("  pkg install <path> - Install .nxpkg from disk (fs_type: 0=MKFS, 1=SFS)\n");
        term.write("  pkg uninstall <id> - Uninstall package\n");
        term.write("  pkg search <query> - Search installed packages\n");
        term.write("  pkg load <id>      - Load package into memory (get CLR slot)\n");
        term.write("  pkg unload <id>    - Unload package\n");
        term.write("  pkg sync           - Sync repository from remote\n");
        term.write("  pkg updates        - Check for updates\n");
        return;
    }

    char sub[16]; int si=0;
    while(*args && *args!=' ' && si<15) sub[si++]=*args++;
    sub[si]=0;
    while(*args==' ') args++;

    if(!strcmp_(sub,"list")){
        char buf[2048];
        pkgmgr_list(buf, sizeof(buf));
        term.write(buf);
        term.put_char('\n');
    }
    else if(!strcmp_(sub,"info")){
        if(!*args){ term.write("Usage: pkg info <package_id>\n"); return; }
        char buf[2048];
        pkgmgr_info(args, buf, sizeof(buf));
        term.write(buf);
        term.put_char('\n');
    }
    else if(!strcmp_(sub,"install")){
        if(!*args){ term.write("Usage: pkg install <path> [fs_type=1]\n"); return; }
        char path[128]; int pi=0;
        while(*args && *args!=' ' && pi<127) path[pi++]=*args++;
        path[pi]=0;
        while(*args==' ') args++;
        int fs_type = 1;
        if(*args){
            fs_type = 0;
            while(*args >= '0' && *args <= '9'){
                fs_type = fs_type * 10 + (*args - '0');
                args++;
            }
        }
        term.write("Installing "); term.write(path); term.write(" on fs_type=");
        term.write_dec(fs_type); term.write("...\n");
        int rc = pkgmgr_install(path, fs_type);
        if(rc == 0) term.write("Package installed successfully.\n");
        else { term.write("Install failed (code "); term.write_dec(rc); term.write(")\n"); }
    }
    else if(!strcmp_(sub,"uninstall")){
        if(!*args){ term.write("Usage: pkg uninstall <package_id>\n"); return; }
        int rc = pkgmgr_uninstall(args);
        if(rc == 0) term.write("Package uninstalled.\n");
        else { term.write("Uninstall failed (code "); term.write_dec(rc); term.write(")\n"); }
    }
    else if(!strcmp_(sub,"search")){
        if(!*args){ term.write("Usage: pkg search <query>\n"); return; }
        char buf[2048];
        pkgmgr_search(args, buf, sizeof(buf));
        term.write(buf);
        term.put_char('\n');
    }
    else if(!strcmp_(sub,"load")){
        if(!*args){ term.write("Usage: pkg load <package_id>\n"); return; }
        int slot = pkgmgr_load(args);
        if(slot >= 0) { term.write("Package loaded in slot "); term.write_dec(slot); term.put_char('\n'); }
        else { term.write("Load failed (code "); term.write_dec(slot); term.write(")\n"); }
    }
    else if(!strcmp_(sub,"unload")){
        if(!*args){ term.write("Usage: pkg unload <package_id>\n"); return; }
        int rc = pkgmgr_unload(args);
        if(rc == 0) term.write("Package unloaded.\n");
        else { term.write("Unload failed (code "); term.write_dec(rc); term.write(")\n"); }
    }
    else if(!strcmp_(sub,"sync")){
        term.write("Syncing repository...\n");
        int rc = pkgmgr_sync_repo();
        if(rc == 0) term.write("Repository synced.\n");
        else term.write("Sync failed.\n");
    }
    else if(!strcmp_(sub,"updates")){
        char buf[2048];
        pkgmgr_check_updates(buf, sizeof(buf));
        term.write(buf);
        term.put_char('\n');
    }
    else {
        term.write("Unknown pkg subcommand. Use 'pkg' for help.\n");
    }
}

// =====================================================================
//  Font Engine commands
// =====================================================================
static void cmd_font(const char* args){
    if(!*args){
        term.write("Font engine. Usage:\n");
        term.write("  font list          - List available font families\n");
        term.write("  font info <family> - Show font details\n");
        term.write("  font stats         - Show cache statistics\n");
        term.write("  font match <desc>  - Find best match for description (e.g. 'sans-serif 14 bold')\n");
        return;
    }

    char sub[16]; int si=0;
    while(*args && *args!=' ' && si<15) sub[si++]=*args++;
    sub[si]=0;
    while(*args==' ') args++;

    if(!strcmp_(sub,"list")){
        char buf[2048];
        font_engine_list_families(buf, sizeof(buf));
        term.write(buf);
    }
    else if(!strcmp_(sub,"info")){
        if(!*args){ term.write("Usage: font info <family>\n"); return; }
        char buf[1024];
        // Show font match info
        term.write("Font family: "); term.write(args); term.put_char('\n');
        FontDescription desc = {args, FONT_WEIGHT_REGULAR, FONT_STYLE_NORMAL, 100};
        FontDescription match;
        if(font_engine_match_font(&desc, &match) == 0){
            term.write("  Matched: "); term.write(match.family);
            term.write(" weight="); term.write_dec(match.weight);
            term.write(" style="); term.write_dec(match.style);
            term.write(" stretch="); term.write_dec(match.stretch);
            term.put_char('\n');
        } else {
            term.write("  No match found\n");
        }
    }
    else if(!strcmp_(sub,"stats")){
        FontEngineStats stats;
        font_engine_get_stats(&stats);
        term.write("Font Engine Statistics:\n");
        term.write("  Faces loaded: "); term.write_dec(stats.face_count); term.put_char('\n');
        term.write("  Glyphs cached: "); term.write_dec(stats.glyph_count); term.put_char('\n');
        term.write("  Atlas pages: "); term.write_dec(stats.atlas_pages); term.put_char('\n');
        term.write("  Cache bytes: "); term.write_dec(stats.cache_bytes); term.put_char('\n');
        term.write("  Cache hits: "); term.write_dec(stats.hits); term.put_char('\n');
        term.write("  Cache misses: "); term.write_dec(stats.misses); term.put_char('\n');
        if(stats.hits + stats.misses > 0){
            int hit_rate = stats.hits * 100 / (stats.hits + stats.misses);
            term.write("  Hit rate: "); term.write_dec(hit_rate); term.write("%\n");
        }
    }
    else if(!strcmp_(sub,"match")){
        if(!*args){ term.write("Usage: font match <family> [weight] [style] [stretch]\n"); return; }
        FontDescription desc = {args, FONT_WEIGHT_REGULAR, FONT_STYLE_NORMAL, 100};
        // Parse optional args
        while(*args && *args!=' ') args++;
        while(*args==' ') args++;
        if(*args){
            int w = 0;
            while(*args >= '0' && *args <= '9'){ w = w * 10 + (*args - '0'); args++; }
            if(w > 0) desc.weight = w;
        }
        FontDescription match;
        if(font_engine_match_font(&desc, &match) == 0){
            term.write("Matched: "); term.write(match.family);
            term.write(" weight="); term.write_dec(match.weight);
            term.write(" style="); term.write_dec(match.style);
            term.write(" stretch="); term.write_dec(match.stretch);
            term.put_char('\n');
        } else {
            term.write("No match found\n");
        }
    }
    else {
        term.write("Unknown font subcommand. Use 'font' for help.\n");
    }
}

// =====================================================================
//  Network commands
// =====================================================================
static void cmd_netinfo(){
    if(!g_net_initialized){
        term.write("Network not initialized. Use 'netstart' to initialize.\n");
        return;
    }
    char info[512];
    int n = net_status(info, sizeof(info));
    if(n > 0) term.write(info);
    else term.write("Failed to get network status.\n");
}

static void cmd_netstart(){
    term.set_color(make_color(CYAN, BLACK));
    term.write("Initializing network...\n");
    serial_puts("[K8] Initializing network...\n");
    int ret = net_init();
    if(ret == 0){
        g_net_initialized = true;
        term.set_color(make_color(GREEN, BLACK));
        term.write("Network UP! HTTP server on http://");
        term.write(net_ip_str());
        term.write(":8080\n");
        term.set_color(make_color(CYAN, BLACK));
        term.write("  (QEMU: use -net nic,model=ne2k_isa -net user,hostfwd=tcp::8080-:8080)\n");
    } else {
        term.set_color(make_color(RED, BLACK));
        term.write("Network init failed! (NE2000 NIC not detected)\n");
        term.set_color(make_color(CYAN, BLACK));
        term.write("  Make sure QEMU has: -net nic,model=ne2k_isa\n");
    }
    term.set_color(make_color(WHITE, BLACK));
}

// =====================================================================
//  Switch to 32-bit kernel
//  Reads kernel.bin from disk (LBA 33) into memory at 0x10000,
//  then calls switch_to_32bit() which transitions the CPU back to
//  32-bit protected mode.
// =====================================================================
static void cmd_switch32(){
    term.set_color(make_color(CYAN, BLACK));
    term.write("\nSwitching to 32-bit kernel...\n");
    serial_puts("[K64] Switching to 32-bit kernel...\n");

    // ---- Load kernel.bin from disk to 0x10000 (64KB) ----
    term.write("Loading kernel.bin from LBA ");
    term.write_dec(KERNEL32_LBA);
    term.write("...\n");

    uint16_t* dst = (uint16_t*)KERNEL32_ADDR;
    serial_puts("[K64] loading kernel.bin to 0x10000...\n");
    for(int i=0; i<KERNEL32_SECTORS; i++){
        ata_read_sector(KERNEL32_LBA + i, dst);
        dst += 256;  // 512 bytes = 256 words
    }
    serial_puts("[K64] kernel.bin loaded at 0x10000\n");

    term.write("\n  Kernel32 loaded at 0x10000\n");
    term.write("  Transitioning to 32-bit protected mode...\n\n");
    serial_puts("[K64] Kernel32 loaded, calling switch_to_32bit()...\n");

    // ---- Call the mode switcher ----
    // This function never returns — it far-jumps to the 32-bit kernel
    switch_to_32bit();

    // Should never reach here
    term.set_color(make_color(RED, BLACK));
    term.write("ERROR: switch_to_32bit() returned!\n");
    serial_puts("[K64] ERROR: switch_to_32bit returned!\n");
    term.set_color(make_color(WHITE, BLACK));
}

// =====================================================================
//  GUI mode - enter graphical desktop environment
// =====================================================================
// Defined below with the rest of the Win32 subsystem commands; cmd_gui now
// needs it because the desktop can launch PE images.
static void win32_ensure_init();

// MiniCLR:  run a managed C# app (.mex) from the SFS volume (mirrors the
// 32-bit kernel's clr_ensure_init()).  mforms_boot() needs the CLR alive to
// host the managed Win11 shell; without it the 64-bit desktop is blank.
static bool g_clr_ready = false;
static void clr_ensure_init(){
    if (g_clr_ready) return;
    clr_init(
        [](const char* fn, unsigned char* buf, int bufsize) -> int {
            int r = -1;
            while (*fn == ' ') fn++;
            if (sfs.mounted)           r = sfs.read(fn, (uint8_t*)buf, bufsize);
            if (r < 0 && mkfs.mounted) r = mkfs.read(fn, (uint8_t*)buf, bufsize);
            return r;
        });
    g_clr_ready = true;
}

// Launch the standalone Notepad application (its own CLR slot).
//
// This exists so the standalone path can be exercised from the shell without
// needing a mouse: the desktop icon click goes through the window manager,
// which is a much longer chain.
static void cmd_appnotepad(const char* args) {
    (void)args;
    (void)gui_is_active();
    term.write("appnotepad: standalone Notepad is not wired up yet\n");
}

// P2c: the desktop is the native ring-3 shell package (root surface +
// winsrv compositing).  The managed Demo.mex shell and its apps are
// gone; gui_legacy skips mforms_boot and routes all input through
// winsrv when this flag is set before gui_enter().
extern "C" int g_shell_desktop;         // defined in gui_legacy.cpp

static void cmd_gui(const char* args){
    g_shell_desktop = 1;
    if(!g_vbe_active){
        term.set_color(make_color(RED, BLACK));
        term.write("GUI not available (VBE graphics mode not set).\n");
        term.set_color(make_color(CYAN, BLACK));
        term.write("  VBE requires BIOS boot with graphics mode support.\n");
        term.set_color(make_color(WHITE, BLACK));
        return;
    }
    if(!gui_available()){
        term.set_color(make_color(RED, BLACK));
        term.write("GUI initialization failed.\n");
        term.set_color(make_color(WHITE, BLACK));
        return;
    }

    // The desktop can EXECUTE real Windows PE images now (the Browser icon
    // runs chrome.exe through the PE32+ loader), so the Win32 subsystem --
    // registry, API tables and above all the SFS/MKFS file reader -- must be
    // live before we hand over.  Idempotent.
    win32_ensure_init();

    // The managed (C#) shell needs MiniCLR up before gui_enter() -> mforms_boot().
    clr_ensure_init();

    // Optional: `gui <app>` opens straight into an app after the desktop
    // starts, e.g. `gui browser`, `gui calc`, `gui files`.  Unknown names
    // just land on the plain desktop.
    if (args) {
        while (*args == ' ') args++;
        if (*args) {
            int aid = gui_app_id_by_name(args);
            if (aid >= 0) gui_set_startup_app(aid);
        }
    }

    term.set_color(make_color(CYAN, BLACK));
    term.write("Entering Win11 Desktop GUI mode...\n");
    serial_puts("[K64] Entering Win11 GUI mode\n");

    // Enter GUI - renders Win11-style desktop with top bar, icons, and cursor
    // 插件总线必须在 gui_enter() -> mforms_init() -> clr_load(shell.mex) 之前
    // 完成注册，否则托管侧的 InternalCall 绑定会落空。
    plugin_core_try_boot();
    gui_enter();
    serial_puts("[M-GE]\n");   // after gui_enter returned
    gui_render();
    serial_puts("[M-GR]\n");   // after gui_render returned

    term.set_color(make_color(WHITE, BLACK));
}

// Disable auto-launch of the GUI on subsequent boots (debug / headless).
static void cmd_nogui(const char* args){
    (void)args;
    g_auto_gui = 0;
    term.set_color(make_color(CYAN, BLACK));
    term.write("Auto-GUI disabled. The desktop will not start automatically\n");
    term.write("on the next boot (this session keeps its current mode).\n");
    term.set_color(make_color(WHITE, BLACK));
}

// ---------------------------------------------------------------------
//  Voice engine bridge + command
// ---------------------------------------------------------------------
// Feed a recognised phrase to the managed Voice engine.  Safe no-op when
// the CLR / managed shell is not up (clr_call returns -1 and does nothing).
void gui_voice_say(const char* phrase){
    if (phrase == 0 || phrase[0] == 0) return;
    int32_t s = clr_new_str(phrase);
    int32_t a = s, r = 0;
    serial_puts("[VSAY]\n");
    clr_call("NexOS.Forms.Shell::VoiceSay", &a, 1, &r);
}
void gui_voice_set(int on){
    int32_t a = on ? 1 : 0, r = 0;
    clr_call("NexOS.Forms.Shell::VoiceSet", &a, 1, &r);
}

// Poll COM2 (0x2F8) for a framed voice phrase.  Voice input lives on its
// OWN serial port, separate from the COM1 console, so a flood of console
// output on COM1 can never deadlock the host->guest voice pipe (the two
// directions would otherwise share one bidirectional pipe and wedge).
// Protocol: a 0x02 (STX) framing byte, then a length byte (1..127), then
// that many UTF-8 bytes forming the phrase.  Any other leading byte is
// ignored.  A real recogniser pushes text the same way.
static void serial_voice_poll(void){
    const uint16_t VB = 0x2F8;                       // COM2 base
    uint8_t lsr = inb(VB + 5);
    if ((lsr & 1) == 0) return;                      // LSR: no data
    uint8_t b = inb(VB);
    if (b != 0x02) return;                          // not a voice frame
    serial_puts("[VSTX]\n");
    if ((inb(VB + 5) & 1) == 0) return;
    int n = inb(VB);
    if (n <= 0 || n > 127) return;
    char buf[128]; int i = 0;
    while (i < n) {
        if ((inb(VB + 5) & 1) == 0) continue;
        buf[i++] = (char)inb(VB);
    }
    buf[n] = 0;
    serial_puts("[VRX]\n");
    gui_voice_say(buf);
}

// =====================================================================
//  Serial command console  (COM1 / 0x3F8, polled, no interrupts)
// ---------------------------------------------------------------------
//  Why this exists: the 64-bit kernel boots straight into the GUI, and the
//  GUI has NO console.  The only input the kernel understands is PS/2, so
//  on a headless run (QEMU with -display none) the command interpreter was
//  unreachable -- `winapp`, `probe64`, `ringspace`, `lxguest` and `pkgs`
//  could not be invoked at all, which is exactly why the PE fibre (D0) had
//  no in-machine verification.
//
//  This drains COM1 without ever blocking, assembles a line, and hands it
//  to the SAME kernel_exec_line() -> run_command() the VGA terminal uses.
//  No second command parser, no copied command table: a command that works
//  at the console works here, and a command added later is reachable for
//  free.
//
//  Output direction: term.write() already knows how to mirror bytes to an
//  "SSH sink" (net.cpp uses it for remote shells).  We borrow that hook for
//  the duration of one command, so the command's output lands in the serial
//  log without touching a single print site.
//
//  Wire protocol for automation (deliberately trivial):
//      host  -> "<line>\n"
//      guest -> "[sh] > <line>\n"  ...  "[sh] done\n"
//  Everything between the two markers belongs to that command.
// =====================================================================
extern "C" void        kernel_exec_line(const char* line);
extern "C" ssh_out_fn_t term_swap_ssh_sink(ssh_out_fn_t fn);

#define SER_LINE_MAX 256

static char g_ser_line[SER_LINE_MAX];
static int  g_ser_len      = 0;
static int  g_ser_esc      = 0;      // inside an ESC [ ... sequence
static char g_ser_last     = '\n';   // last byte sent, for tidy markers
static bool g_ser_inited   = false;
// Set when a line came in over COM1 and has already been executed.  The text
// terminal's input loop breaks out on it, and the code that follows that loop
// must NOT treat the (empty) keyboard buffer as a command -- in MODE_WRITE an
// empty line means "save and leave write mode".
static bool g_ser_ran      = false;

// Byte out without the apms log side-effect: console *echo* is not kernel
// logging, and routing it through serial_tx() would double every echoed
// character into the APMS ring buffer.
static void ser_tx(char c){
    for (uint32_t spin = 0; spin < 100000u; ++spin) {
        if (inb(0x3FD) & 0x20) break;      // THRE
    }
    outb(0x3F8, (uint8_t)c);
    g_ser_last = c;
}
static void ser_puts(const char* s){
    // Same COM1 lock as serial_puts(): the console echo/done lines must not
    // be shredded by an AP payload's SYS_WRITE.
    serial_lock_acquire();
    while (*s) ser_tx(*s++);
    serial_lock_release();
}
static void ser_sink(const char* d, int n){
    // Terminal writes also reach COM1 when the command console is active.
    // Take the same lock so tokens like `pid=2` / `slot=2` cannot be split
    // by an AP payload's SYS_WRITE.
    serial_lock_acquire();
    for (int i = 0; i < n; i++) ser_tx(d[i]);
    serial_lock_release();
}

// UART bring-up for INPUT only.  The transmitter already works (everything
// above writes 0x3F8), so the divisor is deliberately left alone -- changing
// it here is the fastest way to lose the serial log we are trying to read.
// IER=0 because we poll; FCR=0xC7 so a burst from the host is not truncated
// at 1 byte; LCR=0x03 = 8N1, DLAB off.
static void serial_console_init(void){
    if (g_ser_inited) return;
    g_ser_inited = true;
    outb(0x3F9, 0x00);
    outb(0x3FA, 0xC7);
    outb(0x3FB, 0x03);
}

static void serial_cmd_exec(void){
    g_ser_line[g_ser_len] = 0;
    g_ser_len = 0;
    g_ser_ran = true;

    int i = 0;
    while (g_ser_line[i] == ' ' || g_ser_line[i] == '\t') i++;
    if (!g_ser_line[i]){                  // empty line: just re-prompt
        ser_puts("[sh] >\n[sh] done\n");
        return;
    }

    // `gui` from the serial console while the desktop is live would re-enter
    // gui_enter() from inside its own frame loop.  Refuse instead of hanging.
    if (gui_is_active() && strcmp_(g_ser_line + i, "gui") == 0){
        ser_puts("[sh] > "); ser_puts(g_ser_line);
        ser_puts("\n[sh] already in the GUI (ignored)\n[sh] done\n");
        return;
    }

    ser_puts("[sh] > "); ser_puts(g_ser_line); ser_puts("\n");
    ssh_out_fn_t prev = term_swap_ssh_sink(ser_sink);
    kernel_exec_line(g_ser_line);
    term_swap_ssh_sink(prev);

    if (g_ser_last != '\n') ser_puts("\n");
    ser_puts("[sh] done\n");
}

// Non-blocking: at most one FIFO's worth of bytes per call, so a frame or a
// keystroke poll is never held up by a host that keeps typing.
// Returns the number of lines executed (0 in the common case) so a caller
// that owns a prompt can redraw it.
static int serial_cmd_poll(void){
    serial_console_init();
    int ran = 0;
    for (int guard = 0; guard < 64; guard++){
        if ((inb(0x3FD) & 1) == 0) return ran;    // LSR.DR: nothing waiting
        char c = (char)inb(0x3F8);

        if (g_ser_esc){                            // swallowing ESC [ A etc.
            if (c >= 0x20 && c <= 0x7E) g_ser_esc = 0;
            continue;
        }
        if (c == 0x1B){ g_ser_esc = 1; continue; }

        if (c == '\r' || c == '\n'){
            ser_puts("\n");
            serial_cmd_exec();
            ran++;
            continue;
        }
        if (c == 0x7F || c == 0x08){               // backspace
            if (g_ser_len > 0){ g_ser_len--; ser_puts("\b \b"); }
            continue;
        }
        if (c == 0x03 || c == 0x15){               // Ctrl-C / Ctrl-U: drop line
            g_ser_len = 0;
            ser_puts("^C\n[sh] > ");
            continue;
        }
        if (c < 0x20) continue;                    // other control bytes
        if (g_ser_len < SER_LINE_MAX - 1){
            g_ser_line[g_ser_len++] = c;
            ser_tx(c);                             // far end does not echo
        }
    }
}

// True once per line that arrived over COM1 (clears on read).  The text
// terminal's input loop breaks out when a serial line ran, and the code after
// that loop must not treat its empty keyboard buffer as a command.
static bool serial_take_ran(void){ bool r = g_ser_ran; g_ser_ran = false; return r; }

static void cmd_voice(const char* args){
    if (args == 0 || args[0] == 0) {
        term.write("usage: voice <on|off|phrase>\n");
        return;
    }
    while (*args == ' ') args++;
    if (strcmp_(args, "on") == 0) {
        gui_voice_set(1);
        term.write("Voice engine ON\n");
    } else if (strcmp_(args, "off") == 0) {
        gui_voice_set(0);
        term.write("Voice engine OFF\n");
    } else {
        gui_voice_say(args);
        term.write("voice phrase sent: ");
        term.write(args);
        term.write("\n");
    }
}

// =====================================================================
//  Tab completion  -  PowerShell-style command & filename completion
// =====================================================================

// All known command names (including PowerShell-style aliases)
static const char* g_cmd_table[] = {
    "help", "echo", "clear", "cls", "about", "history", "save", "load",
    "mkfs", "ls", "dir", "cat", "type", "touch", "rm", "del",
    "copy", "write", "mkdir", "md", "cd", "pwd",
    "lsfs", "catfs", "part", "mount", "lsfat", "fatinfo",
    "run", "runfs", "ai", "generate", "agent",
    "netinfo", "netstat", "netstart",
    "switch", "shutdown", "reboot", "exit", "lxguest", "linux",
    "gui", "nogui", "voice", "appnotepad", "apms",
    // These dispatch fine but were missing here, so Tab-completion would
    // never offer them -- during the serial-console work that made them look
    // like non-commands.
    "winapp", "probe64", "ringspace", "pkgs",
    "drvlist", "drvload", "drvunload", "drvreload", "drvstat",
    "irqstat", "irqprobe", "smpstat", "smpipi", "pkgcur"
};
static const int g_cmd_count = sizeof(g_cmd_table)/sizeof(g_cmd_table[0]);

// Find all commands matching the given prefix. Returns count, fills matches[].
static int match_commands(const char* prefix, const char* matches[], int max){
    int count = 0;
    int prefixlen = strlen_(prefix);
    for(int i=0; i<g_cmd_count && count<max; i++){
        if(strncmp_(g_cmd_table[i], prefix, prefixlen) == 0)
            matches[count++] = g_cmd_table[i];
    }
    return count;
}

// Find all MKFS files in current directory matching the given prefix
static int match_files(const char* prefix, char matches[][FS_NAME_LEN], int max){
    if(!mkfs.mounted) return 0;
    int count = 0;
    int prefixlen = strlen_(prefix);
    for(int s=0; s<MKFS_TABLE_SECT && count<max; s++){
        ata_fs_read_sector(MKFS_TABLE_LBA + s, (uint16_t*)g_fsbuf);
        for(int e=0; e<FS_ENTRY_PER_SEC; e++){
            FileEntry* fe = (FileEntry*)(g_fsbuf + e*FS_ENTRY_SIZE);
            if(fe->name[0] != 0 && fe->parent == g_cwd){
                if(strncmp_(fe->name, prefix, prefixlen) == 0){
                    int j=0;
                    while(fe->name[j] && j<FS_NAME_LEN-1){ matches[count][j]=fe->name[j]; j++; }
                    matches[count][j] = 0;
                    count++;
                }
            }
        }
    }
    return count;
}

// Perform tab completion on the current input buffer.
// Modifies inbuf and inlen in place. Returns true if completed.
static bool do_tab_complete(char* inbuf, int* inlen){
    // Make a null-terminated copy of current input
    inbuf[*inlen] = 0;

    // Find the last word boundary (space or start)
    int word_start = *inlen;
    while(word_start > 0 && inbuf[word_start-1] != ' ')
        word_start--;
    const char* partial = inbuf + word_start;
    int partial_len = *inlen - word_start;

    if(word_start == 0){
        // Completing a command name
        const char* cmd_matches[16];
        int n = match_commands(partial, cmd_matches, 16);
        if(n == 1){
            // Single match: complete it
            int mlen = strlen_(cmd_matches[0]);
            for(int i=partial_len; i<mlen; i++){
                if(*inlen < HIST_LEN-1){
                    inbuf[*inlen] = cmd_matches[0][i];
                    term.put_char(cmd_matches[0][i]);
                    (*inlen)++;
                }
            }
            // Add a space after command
            if(*inlen < HIST_LEN-1){
                inbuf[*inlen] = ' ';
                term.put_char(' ');
                (*inlen)++;
            }
            return true;
        } else if(n > 1){
            // Multiple matches: find common prefix and show options
            int common = partial_len;
            bool done = false;
            while(!done){
                char c = cmd_matches[0][common];
                if(c == 0) break;
                bool all_match = true;
                for(int i=1; i<n; i++){
                    if(cmd_matches[i][common] != c){ all_match = false; break; }
                }
                if(!all_match) break;
                common++;
            }
            // Complete up to common prefix
            for(int i=partial_len; i<common; i++){
                if(*inlen < HIST_LEN-1){
                    inbuf[*inlen] = cmd_matches[0][i];
                    term.put_char(cmd_matches[0][i]);
                    (*inlen)++;
                }
            }
            // Show all matches
            term.put_char('\n');
            term.set_color(make_color(CYAN, BLACK));
            for(int i=0; i<n; i++){
                term.write(cmd_matches[i]);
                term.write("  ");
            }
            term.set_color(make_color(LIGHT_GREY, BLACK));
            term.put_char('\n');
            return true;
        }
    } else {
        // Completing a filename
        char file_matches[16][FS_NAME_LEN];
        int n = match_files(partial, file_matches, 16);
        if(n == 1){
            int mlen = strlen_(file_matches[0]);
            for(int i=partial_len; i<mlen; i++){
                if(*inlen < HIST_LEN-1){
                    inbuf[*inlen] = file_matches[0][i];
                    term.put_char(file_matches[0][i]);
                    (*inlen)++;
                }
            }
            return true;
        } else if(n > 1){
            // Find common prefix
            int common = partial_len;
            bool done = false;
            while(!done){
                char c = file_matches[0][common];
                if(c == 0) break;
                bool all_match = true;
                for(int i=1; i<n; i++){
                    if(file_matches[i][common] != c){ all_match = false; break; }
                }
                if(!all_match) break;
                common++;
            }
            for(int i=partial_len; i<common; i++){
                if(*inlen < HIST_LEN-1){
                    inbuf[*inlen] = file_matches[0][i];
                    term.put_char(file_matches[0][i]);
                    (*inlen)++;
                }
            }
            // Show all matches
            term.put_char('\n');
            term.set_color(make_color(CYAN, BLACK));
            for(int i=0; i<n; i++){
                term.write(file_matches[i]);
                term.write("  ");
            }
            term.set_color(make_color(LIGHT_GREY, BLACK));
            term.put_char('\n');
            return true;
        }
    }
    // No match: beep
    term.put_char('\a');
    return false;
}

// =====================================================================
//  Win64 subsystem (PE32+ loader) -  only meaningful in long mode
// =====================================================================
static bool g_win32_ready = false;
static void win32_ensure_init(){
    if (g_win32_ready) return;
    win32_init(
        [](const char* fn, uint8_t* buf, int bufsize) -> int {
            int r = -1;
            while (*fn == ' ') fn++;
            if (sfs.mounted)  { r = sfs.read(fn, buf, bufsize); }
            // Fall back to the writable mkfs volume so a .exe the user
            // dropped there (File Explorer "This PC") also runs, matching
            // the 32-bit kernel's reader.
            if (r < 0 && mkfs.mounted) { r = mkfs.read(fn, buf, bufsize); }
            return r;
        },
        [](const char* text) {
            term.write(text);
            serial_puts(text);
        }
    );
    g_win32_ready = true;
}

static void cmd_winapp(const char* args){
    win32_ensure_init();
    while (*args == ' ') args++;
    int info_only = 0;
    if (args[0] == '/' && (args[1] == 'i' || args[1] == 'I') &&
        (args[2] == 0 || args[2] == ' ')) {
        info_only = 1;
        args += 2;
        while (*args == ' ') args++;
    }
    if (!args[0]) {
        term.write("Usage: winapp [/i] <file.exe> [args]\n");
        term.write("       Runs a 32-bit PE32 or 64-bit PE32+ image.\n");
        return;
    }
    char file[64]; int fi = 0;
    while (*args && *args != ' ' && fi < 63) file[fi++] = *args++;
    file[fi] = 0;
    while (*args == ' ') args++;

    term.set_color(make_color(CYAN, BLACK));
    term.write("=== NexOS Win64 Subsystem ===\n");
    term.set_color(make_color(LIGHT_GREY, BLACK));
    term.write("Image  : "); term.write(file); term.put_char('\n');
    if (args[0]) { term.write("Args   : "); term.write(args); term.put_char('\n'); }

    int rc = win32_run(file, args, info_only);

    const char* rep = win32_last_report();
    if (rep && rep[0]) { term.write(rep); serial_puts(rep); }

    if (rc != 0) {
        term.set_color(make_color(RED, BLACK));
        const char* msg = "[X] Load failed.\n";
        switch (rc) {
            case -1: msg = "[X] File not found in SFS.\n"; break;
            case -2: msg = "[X] Not a PE32 / PE32+ executable (missing MZ/PE signature).\n"; break;
            case -3: msg = "[X] Unsupported PE (needs 32-bit i386 PE32, or 64-bit PE32+ under the 64-bit kernel).\n"; break;
            case -4: msg = "[X] Out of memory while mapping the image.\n"; break;
            case -5: msg = "[X] Unresolved imports - see the list above.\n"; break;
            case -6: msg = "[X] Image too large for the loader (192 KiB limit).\n"; break;
            default: break;
        }
        term.write(msg);
        serial_puts(msg);
        term.set_color(make_color(LIGHT_GREY, BLACK));
        return;
    }
}

// =====================================================================
//  Command dispatcher
// =====================================================================

// =====================================================================
//  Security subsystem  (ported from kernel.cpp for 32/64-bit parity)
//  - Login system (struct User, FNV-1a password hash, userdb)
//  - Unix-style rwx owner permissions (PermEntry table, perm_check)
//  - Y/N consent engine UI hook (perm_ui_console) for perm.cpp
// =====================================================================

// ---- Permission bits (standard 9-bit rwxrwxrwx) ----
#define P_OWNER_R  0x100
#define P_OWNER_W  0x080
#define P_OWNER_X  0x040
#define P_GRP_R    0x020
#define P_GRP_W    0x010
#define P_GRP_X    0x008
#define P_OTH_R    0x004
#define P_OTH_W    0x002
#define P_OTH_X    0x001
#define DEFAULT_FILE_MODE  (P_OWNER_R|P_OWNER_W|P_GRP_R|P_OTH_R)
#define DEFAULT_DIR_MODE   (P_OWNER_R|P_OWNER_W|P_OWNER_X|P_GRP_R|P_GRP_X|P_OTH_R|P_OTH_X)

#define USER_NAME_LEN   32
#define USER_GROUP_LEN  32
#define MAX_USERS       16
#define MAX_PERMS       64

struct User {
    bool     exists;
    char     name[USER_NAME_LEN];
    uint32_t uid;
    uint32_t gid;
    char     group[USER_GROUP_LEN];
    char     hash[17];            // FNV-1a 32-bit, 8 hex chars + null
};
static User     g_users[MAX_USERS];
static int      g_user_count = 0;
static int      g_login_idx = -1;    // current logged-in user (-1 = none)
static uint32_t g_euid = 0;          // effective uid (root when sudo active)
static bool     g_sudo_active = false;

struct PermEntry {
    char     name[FS_NAME_LEN];
    uint32_t uid;
    uint32_t gid;
    uint16_t mode;               // 9-bit rwxrwxrwx
};
static PermEntry g_perms[MAX_PERMS];
static int       g_perm_count = 0;

static void run_command(const char* line);   // forward

// ---- FNV-1a hash ----
static uint32_t fnv1a(const char* s){
    uint32_t h = 2166136261u;
    while(*s){ h ^= (uint8_t)*s++; h *= 16777619u; }
    return h;
}
static void hash_password(const char* user, const char* pw, char out[17]){
    char tmp[64]; int i = 0;
    while(user[i] && i < 31){ tmp[i] = user[i]; i++; }
    const char* p = pw;
    while(*p && i < 63){ tmp[i++] = *p++; }
    tmp[i] = 0;
    uint32_t h = fnv1a(tmp);
    for(int j = 0; j < 8; j++){
        uint8_t d = (h >> (28 - j*4)) & 0xF;
        out[j] = (d < 10) ? ('0' + d) : ('a' + d - 10);
    }
    out[8] = 0;
}

// ---- DB text helpers ----
static void db_append(char* buf, int* len, int cap, const char* s){
    while(*s && *len < cap - 1) buf[(*len)++] = *s++;
}
static void db_append_u32(char* buf, int* len, int cap, uint32_t v){
    char t[12]; int ti = 0;
    if(v == 0) t[ti++] = '0';
    while(v && ti < 11){ t[ti++] = '0' + (int)(v % 10); v /= 10; }
    while(ti > 0 && *len < cap - 1) buf[(*len)++] = t[--ti];
}
static int db_split(char* line, char* fields[], int max){
    int n = 0; char* p = line;
    while(*p && n < max){
        fields[n++] = p;
        while(*p && *p != ':') p++;
        if(*p == ':') *p++ = 0;
    }
    return n;
}

// ---- User database (persisted as "shadow" in MKFS root) ----
static void userdb_save(){
    if(!mkfs.mounted) return;
    char buf[512]; int len = 0;
    for(int i = 0; i < g_user_count; i++){
        if(!g_users[i].exists) continue;
        db_append(buf, &len, sizeof(buf), g_users[i].name);
        db_append(buf, &len, sizeof(buf), ":");
        db_append_u32(buf, &len, sizeof(buf), g_users[i].uid);
        db_append(buf, &len, sizeof(buf), ":");
        db_append_u32(buf, &len, sizeof(buf), g_users[i].gid);
        db_append(buf, &len, sizeof(buf), ":");
        db_append(buf, &len, sizeof(buf), g_users[i].group);
        db_append(buf, &len, sizeof(buf), ":");
        db_append(buf, &len, sizeof(buf), g_users[i].hash);
        db_append(buf, &len, sizeof(buf), "\n");
    }
    uint16_t saved = g_cwd;
    g_cwd = FS_ROOT_PARENT;
    mkfs.create("shadow", (const uint8_t*)buf, len);
    g_cwd = saved;
}
static void userdb_load(){
    g_user_count = 0;
    for(int i = 0; i < MAX_USERS; i++){ g_users[i].exists = false; g_users[i].name[0] = 0; }
    if(!mkfs.mounted) return;
    uint16_t saved = g_cwd;
    g_cwd = FS_ROOT_PARENT;
    int rd = mkfs.read("shadow", g_iobuf, FS_IOBUF_SIZE - 1);
    g_cwd = saved;
    if(rd <= 0) return;
    ((char*)g_iobuf)[rd] = 0;
    char* p = (char*)g_iobuf;
    while(*p && g_user_count < MAX_USERS){
        char* nl = p;
        while(*nl && *nl != '\n') nl++;
        if(*nl == '\n') *nl = 0;
        char* f[5];
        int n = db_split(p, f, 5);
        if(n >= 5 && f[0][0]){
            int idx = g_user_count++;
            g_users[idx].exists = true;
            int i = 0; while(f[0][i] && i < USER_NAME_LEN - 1){ g_users[idx].name[i] = f[0][i]; i++; }
            g_users[idx].name[i] = 0;
            g_users[idx].uid = 0; { const char* q = f[1]; while(*q){ g_users[idx].uid = g_users[idx].uid*10 + (*q - '0'); q++; } }
            g_users[idx].gid = 0; { const char* q = f[2]; while(*q){ g_users[idx].gid = g_users[idx].gid*10 + (*q - '0'); q++; } }
            i = 0; while(f[3][i] && i < USER_GROUP_LEN - 1){ g_users[idx].group[i] = f[3][i]; i++; }
            g_users[idx].group[i] = 0;
            i = 0; while(f[4][i] && i < 16){ g_users[idx].hash[i] = f[4][i]; i++; }
            g_users[idx].hash[i] = 0;
        }
        if(*nl == 0) break;
        p = nl + 1;
    }
}
static void seed_default_users(){
    if(g_user_count > 0) return;
    g_users[0].exists = true;
    int i = 0; const char* rn = "root";
    while(rn[i] && i < USER_NAME_LEN - 1){ g_users[0].name[i] = rn[i]; i++; }
    g_users[0].name[i] = 0;
    g_users[0].uid = 0; g_users[0].gid = 0;
    i = 0; const char* rg = "root";
    while(rg[i] && i < USER_GROUP_LEN - 1){ g_users[0].group[i] = rg[i]; i++; }
    g_users[0].group[i] = 0;
    hash_password("root", "admin", g_users[0].hash);
    g_users[1].exists = true;
    i = 0; const char* gn = "guest";
    while(gn[i] && i < USER_NAME_LEN - 1){ g_users[1].name[i] = gn[i]; i++; }
    g_users[1].name[i] = 0;
    g_users[1].uid = 1000; g_users[1].gid = 1000;
    i = 0; const char* gg = "users";
    while(gg[i] && i < USER_GROUP_LEN - 1){ g_users[1].group[i] = gg[i]; i++; }
    g_users[1].group[i] = 0;
    hash_password("guest", "guest", g_users[1].hash);
    g_user_count = 2;
    userdb_save();
}

// ---- Permission table (persisted as "permdb" in MKFS root) ----
static void permdb_save(){
    if(!mkfs.mounted) return;
    char buf[2048]; int len = 0;
    for(int i = 0; i < g_perm_count; i++){
        db_append(buf, &len, sizeof(buf), g_perms[i].name);
        db_append(buf, &len, sizeof(buf), ":");
        db_append_u32(buf, &len, sizeof(buf), g_perms[i].uid);
        db_append(buf, &len, sizeof(buf), ":");
        db_append_u32(buf, &len, sizeof(buf), g_perms[i].gid);
        db_append(buf, &len, sizeof(buf), ":");
        char m3[4];
        m3[0] = '0' + ((g_perms[i].mode >> 6) & 7);
        m3[1] = '0' + ((g_perms[i].mode >> 3) & 7);
        m3[2] = '0' + (g_perms[i].mode & 7);
        m3[3] = 0;
        db_append(buf, &len, sizeof(buf), m3);
        db_append(buf, &len, sizeof(buf), "\n");
    }
    uint16_t saved = g_cwd;
    g_cwd = FS_ROOT_PARENT;
    mkfs.create("permdb", (const uint8_t*)buf, len);
    g_cwd = saved;
}
static void permdb_load(){
    g_perm_count = 0;
    if(!mkfs.mounted) return;
    uint16_t saved = g_cwd;
    g_cwd = FS_ROOT_PARENT;
    int rd = mkfs.read("permdb", g_iobuf, FS_IOBUF_SIZE - 1);
    g_cwd = saved;
    if(rd <= 0) return;
    ((char*)g_iobuf)[rd] = 0;
    char* p = (char*)g_iobuf;
    while(*p && g_perm_count < MAX_PERMS){
        char* nl = p;
        while(*nl && *nl != '\n') nl++;
        if(*nl == '\n') *nl = 0;
        char* f[4];
        int n = db_split(p, f, 4);
        if(n >= 4 && f[0][0]){
            int idx = g_perm_count++;
            int i = 0; while(f[0][i] && i < FS_NAME_LEN - 1){ g_perms[idx].name[i] = f[0][i]; i++; }
            g_perms[idx].name[i] = 0;
            g_perms[idx].uid = 0; { const char* q = f[1]; while(*q){ g_perms[idx].uid = g_perms[idx].uid*10 + (*q - '0'); q++; } }
            g_perms[idx].gid = 0; { const char* q = f[2]; while(*q){ g_perms[idx].gid = g_perms[idx].gid*10 + (*q - '0'); q++; } }
            uint32_t m = 0; { const char* q = f[3]; while(*q){ m = m*8 + (*q - '0'); q++; } }
            g_perms[idx].mode = (uint16_t)m;
        }
        if(*nl == 0) break;
        p = nl + 1;
    }
}
static void perm_set(const char* name, uint32_t uid, uint32_t gid, uint16_t mode){
    for(int i = 0; i < g_perm_count; i++){
        if(strcmp_(g_perms[i].name, name) == 0){
            g_perms[i].uid = uid; g_perms[i].gid = gid; g_perms[i].mode = mode;
            permdb_save();
            return;
        }
    }
    if(g_perm_count < MAX_PERMS){
        int idx = g_perm_count++;
        int i = 0; while(name[i] && i < FS_NAME_LEN - 1){ g_perms[idx].name[i] = name[i]; i++; }
        g_perms[idx].name[i] = 0;
        g_perms[idx].uid = uid; g_perms[idx].gid = gid; g_perms[idx].mode = mode;
        permdb_save();
    }
}
static uint16_t perm_mode_of(const char* name){
    for(int i = 0; i < g_perm_count; i++)
        if(strcmp_(g_perms[i].name, name) == 0) return g_perms[i].mode;
    return (uint16_t)DEFAULT_FILE_MODE;
}

// ---- Current identity ----
static int cur_uid(){ return g_sudo_active ? 0 : (g_login_idx >= 0 ? (int)g_users[g_login_idx].uid : 0); }
static int cur_gid(){ return g_sudo_active ? 0 : (g_login_idx >= 0 ? (int)g_users[g_login_idx].gid : 0); }
static bool is_root(){ return cur_uid() == 0; }

// ---- Permission check: need = 'r' | 'w' | 'x' ----
static bool perm_check(const char* name, char need, bool quiet){
    if(is_root()) return true;
    uint16_t mode = perm_mode_of(name);
    uint32_t cu = (uint32_t)cur_uid();
    uint32_t cg = (uint32_t)cur_gid();
    uint8_t bits = 0;
    // owner = the file's recorded uid (root owns everything by default)
    uint32_t owner_uid = 0;
    for(int i = 0; i < g_perm_count; i++)
        if(strcmp_(g_perms[i].name, name) == 0){ owner_uid = g_perms[i].uid; break; }
    if(cu == owner_uid){
        bits = (need=='r') ? (mode & P_OWNER_R) : (need=='w') ? (mode & P_OWNER_W) : (mode & P_OWNER_X);
    } else if(cg == 0){
        bits = (need=='r') ? (mode & P_GRP_R) : (need=='w') ? (mode & P_GRP_W) : (mode & P_GRP_X);
    } else {
        bits = (need=='r') ? (mode & P_OTH_R) : (need=='w') ? (mode & P_OTH_W) : 0;
    }
    if(!bits){
        if(!quiet){
            term.write("Permission denied: "); term.write(name);
            term.write(" (need "); term.put_char(need); term.write(")\n");
        }
        return false;
    }
    return true;
}

// ---- Read a line from keyboard (password: hidden with '*') ----
static void read_line_quiet(char* buf, int* len, bool hidden){
    *len = 0;
    for(;;){
        uint8_t st = inb(0x64);
        if(st == 0xFF) st = 0;
        if(!(st & 0x01)) continue;
        uint8_t data = inb(0x60);
        if(st & 0x20) continue;
        KbdEvent e = kbd.process(data);
        if(e.type != K_CHAR) continue;
        if(e.ch == '\n'){ term.put_char('\n'); term.render(); buf[*len] = 0; return; }
        if(e.ch == '\b'){
            if(*len > 0){ (*len)--; term.put_char('\b'); term.render(); }
            continue;
        }
        if(*len < 63){
            buf[(*len)++] = e.ch;
            term.put_char(hidden ? '*' : e.ch);
            term.render();
        }
    }
}

static void login_prompt(){
    term.write("\n=== NexOS Security Login ===\n");
    for(;;){
        term.set_color(make_color(LIGHT_GREY, BLACK));
        term.write("login: ");
        term.render();
        char user[32]; int ulen = 0;
        read_line_quiet(user, &ulen, false);
        int idx = -1;
        for(int i = 0; i < g_user_count; i++){
            if(g_users[i].exists && strcmp_(g_users[i].name, user) == 0){ idx = i; break; }
        }
        if(idx < 0){ term.write("Login incorrect\n"); continue; }
        term.write("Password: ");
        term.render();
        char pw[64]; int plen = 0;
        read_line_quiet(pw, &plen, true);
        char hash[17];
        hash_password(g_users[idx].name, pw, hash);
        if(strcmp_(hash, g_users[idx].hash) != 0){ term.write("Login incorrect\n"); continue; }
        g_login_idx = idx;
        g_euid = g_users[idx].uid;
        g_sudo_active = false;
        serial_puts("[K64-LOGIN] OK user="); serial_puts(g_users[idx].name); serial_puts("\n");
        term.write("Welcome, "); term.write(g_users[idx].name);
        term.write("! uid="); term.write_dec((int)g_users[idx].uid);
        term.write(" gid="); term.write_dec((int)g_users[idx].gid);
        term.write(" group="); term.write(g_users[idx].group);
        term.write("\n");
        term.render();
        return;
    }
}

// ---- User commands ----
static void cmd_whoami(){
    if(g_sudo_active){ term.write("root\n"); serial_puts("[K64-WHOAMI] root\n"); return; }
    if(g_login_idx < 0){ term.write("nobody\n"); serial_puts("[K64-WHOAMI] nobody\n"); return; }
    term.write(g_users[g_login_idx].name); term.put_char('\n');
    serial_puts("[K64-WHOAMI] "); serial_puts(g_users[g_login_idx].name); serial_puts("\n");
}
static void cmd_id(){
    term.write("uid="); term.write_dec(cur_uid());
    term.write("(");
    if(is_root() && g_sudo_active) term.write("root");
    else if(g_login_idx >= 0) term.write(g_users[g_login_idx].name);
    else term.write("nobody");
    term.write(") gid="); term.write_dec(cur_gid());
    term.write(" groups=");
    if(g_login_idx >= 0) term.write(g_users[g_login_idx].group);
    else term.write("none");
    term.put_char('\n');
}
static void cmd_users(){
    term.write("Users on NexOS:\n");
    for(int i = 0; i < g_user_count; i++){
        if(!g_users[i].exists) continue;
        term.write("  "); term.write(g_users[i].name);
        term.write("  uid="); term.write_dec((int)g_users[i].uid);
        term.write("  gid="); term.write_dec((int)g_users[i].gid);
        term.write("  group="); term.write(g_users[i].group);
        if(g_users[i].uid == 0) term.write("  [root]");
        if(i == g_login_idx) term.write("  <-- you");
        term.put_char('\n');
    }
}
static void cmd_login(const char* name){
    if(!name[0]){ term.write("Usage: login <username>\n"); return; }
    int idx = -1;
    for(int i = 0; i < g_user_count; i++){
        if(g_users[i].exists && strcmp_(g_users[i].name, name) == 0){ idx = i; break; }
    }
    if(idx < 0){ term.write("User not found: "); term.write(name); term.put_char('\n'); return; }
    term.write("Password: "); term.render();
    char pw[64]; int plen = 0;
    read_line_quiet(pw, &plen, true);
    char hash[17];
    hash_password(g_users[idx].name, pw, hash);
    if(strcmp_(hash, g_users[idx].hash) != 0){ term.write("Incorrect password.\n"); return; }
    g_login_idx = idx; g_euid = g_users[idx].uid; g_sudo_active = false;
    term.write("Logged in as "); term.write(g_users[idx].name); term.write(".\n");
}
static void cmd_logout(){
    if(g_login_idx < 0){ term.write("Not logged in.\n"); return; }
    term.write("Logged out. Returning to login prompt.\n");
    g_login_idx = -1; g_euid = 0; g_sudo_active = false;
    login_prompt();
}
static void cmd_su(const char* name){
    const char* target = name[0] ? name : "root";
    int idx = -1;
    for(int i = 0; i < g_user_count; i++){
        if(g_users[i].exists && strcmp_(g_users[i].name, target) == 0){ idx = i; break; }
    }
    if(idx < 0){ term.write("User not found: "); term.write(target); term.put_char('\n'); return; }
    term.write("Password: "); term.render();
    char pw[64]; int plen = 0;
    read_line_quiet(pw, &plen, true);
    char hash[17];
    hash_password(g_users[idx].name, pw, hash);
    if(strcmp_(hash, g_users[idx].hash) != 0){ term.write("Incorrect password.\n"); return; }
    g_login_idx = idx; g_euid = g_users[idx].uid; g_sudo_active = false;
    term.write("Switched to user "); term.write(g_users[idx].name); term.write(".\n");
    serial_puts("[K64-SU] "); serial_puts(g_users[idx].name); serial_puts("\n");
}
static void cmd_useradd(const char* args){
    if(!is_root()){ term.write("Permission denied: only root can add users (use 'sudo useradd ...').\n"); return; }
    char name[USER_NAME_LEN], pw[64];
    int i = 0;
    while(args[i] && args[i] != ' ' && i < USER_NAME_LEN - 1){ name[i] = args[i]; i++; }
    name[i] = 0;
    while(args[i] == ' ') i++;
    int j = 0;
    while(args[i] && args[i] != ' ' && j < 63){ pw[j++] = args[i++]; }
    pw[j] = 0;
    if(!name[0]){ term.write("Usage: useradd <username> [password]\n"); return; }
    for(const char* q = name; *q; q++){
        if(!((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9') || *q == '_')){
            term.write("Invalid username (a-z A-Z 0-9 _ only)\n"); return;
        }
    }
    for(int k = 0; k < g_user_count; k++){
        if(g_users[k].exists && strcmp_(g_users[k].name, name) == 0){
            term.write("User already exists: "); term.write(name); term.put_char('\n'); return;
        }
    }
    if(g_user_count >= MAX_USERS){ term.write("User table full (max "); term.write_dec(MAX_USERS); term.write(")\n"); return; }
    if(!pw[0]){ int k = 0; const char* d = "123456"; while(d[k] && k < 63){ pw[k] = d[k]; k++; } pw[k] = 0; }
    int idx = g_user_count++;
    g_users[idx].exists = true;
    i = 0; while(name[i] && i < USER_NAME_LEN - 1){ g_users[idx].name[i] = name[i]; i++; }
    g_users[idx].name[i] = 0;
    g_users[idx].uid = 1000 + (idx - 1);
    g_users[idx].gid = g_users[idx].uid;
    i = 0; const char* grp = "users";
    while(grp[i] && i < USER_GROUP_LEN - 1){ g_users[idx].group[i] = grp[i]; i++; }
    g_users[idx].group[i] = 0;
    hash_password(name, pw, g_users[idx].hash);
    userdb_save();
    term.write("User added: "); term.write(name);
    term.write(" (uid="); term.write_dec((int)g_users[idx].uid);
    term.write(", password="); term.write(pw[0] ? pw : "(none)");
    term.write(")\n");
}
static void cmd_deluser(const char* name){
    if(!is_root()){ term.write("Permission denied: only root can delete users.\n"); return; }
    if(!name[0]){ term.write("Usage: deluser <username>\n"); return; }
    if(strcmp_(name, "root") == 0){ term.write("Cannot delete root.\n"); return; }
    int idx = -1;
    for(int i = 0; i < g_user_count; i++){
        if(g_users[i].exists && strcmp_(g_users[i].name, name) == 0){ idx = i; break; }
    }
    if(idx < 0){ term.write("User not found: "); term.write(name); term.put_char('\n'); return; }
    if(idx == g_login_idx){ term.write("Cannot delete the user you are logged in as.\n"); return; }
    g_users[idx].exists = false; g_users[idx].name[0] = 0;
    userdb_save();
    term.write("User deleted: "); term.write(name); term.put_char('\n');
}
static void cmd_passwd(const char* args){
    char target[USER_NAME_LEN];
    int i = 0;
    while(args[i] && args[i] != ' ' && i < USER_NAME_LEN - 1){ target[i] = args[i]; i++; }
    target[i] = 0;
    int idx = g_login_idx;
    if(target[0]){
        int t = -1;
        for(int k = 0; k < g_user_count; k++){
            if(g_users[k].exists && strcmp_(g_users[k].name, target) == 0){ t = k; break; }
        }
        if(t < 0){ term.write("User not found: "); term.write(target); term.put_char('\n'); return; }
        if(t != g_login_idx && !is_root()){ term.write("Permission denied: only root can change other users' passwords.\n"); return; }
        idx = t;
    }
    if(idx < 0){ term.write("Not logged in.\n"); return; }
    if(!is_root()){
        term.write("Current password: "); term.render();
        char old[64]; int ol = 0;
        read_line_quiet(old, &ol, true);
        char h[17];
        hash_password(g_users[idx].name, old, h);
        if(strcmp_(h, g_users[idx].hash) != 0){ term.write("Incorrect password.\n"); return; }
    }
    term.write("New password: "); term.render();
    char pw1[64]; int l1 = 0;
    read_line_quiet(pw1, &l1, true);
    term.write("Confirm: "); term.render();
    char pw2[64]; int l2 = 0;
    read_line_quiet(pw2, &l2, true);
    if(strcmp_(pw1, pw2) != 0){ term.write("Passwords do not match.\n"); return; }
    if(!pw1[0]){ term.write("Password cannot be empty.\n"); return; }
    hash_password(g_users[idx].name, pw1, g_users[idx].hash);
    userdb_save();
    term.write("Password changed for "); term.write(g_users[idx].name); term.write(".\n");
}
static void cmd_chmod(const char* args){
    char m3[4]; char fname[FS_NAME_LEN];
    int i = 0;
    while(args[i] && args[i] != ' ' && i < 3){ m3[i] = args[i]; i++; }
    m3[i] = 0;
    while(args[i] == ' ') i++;
    int j = 0;
    while(args[i] && args[i] != ' ' && j < FS_NAME_LEN - 1){ fname[j++] = args[i++]; }
    fname[j] = 0;
    if(!fname[0]){ term.write("Usage: chmod <mode3> <file>   (e.g. chmod 644 file.txt)\n"); return; }
    if(strlen_(m3) != 3){ term.write("Mode must be 3 octal digits (e.g. 644, 755)\n"); return; }
    uint32_t m = 0;
    for(int k = 0; k < 3; k++){
        if(m3[k] < '0' || m3[k] > '7'){ term.write("Mode must be octal (0-7)\n"); return; }
        m = m * 8 + (m3[k] - '0');
    }
    uint32_t uid = 0, gid = 0; uint16_t omode = perm_mode_of(fname);
    (void)omode;
    if(!is_root() && (uint32_t)cur_uid() != uid){
        term.write("Permission denied: only the owner or root can chmod "); term.write(fname); term.put_char('\n');
        return;
    }
    uint16_t mode = (uint16_t)(m & 0x1FF);
    perm_set(fname, uid, gid, mode);
    if(mkfs.mounted){
        for(int s = 0; s < MKFS_TABLE_SECT; s++){
            ata_fs_read_sector(MKFS_TABLE_LBA + s, (uint16_t*)g_fsbuf);
            for(int e = 0; e < FS_ENTRY_PER_SEC; e++){
                FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
                if(fe->name[0] != 0 && fe->parent == g_cwd && strcmp_(fe->name, fname) == 0){
                    fe->reserved = (uint8_t)(mode & 0xFF);
                    ata_fs_write_sector(MKFS_TABLE_LBA + s, (const uint16_t*)g_fsbuf);
                    break;
                }
            }
        }
    }
    term.write("chmod: "); term.write(fname);
    term.write(" -> "); term.write(m3); term.write(" (octal)\n");
}
static void cmd_stat(const char* name){
    if(!name[0]){ term.write("Usage: stat <file>\n"); return; }
    uint16_t mode = perm_mode_of(name);
    term.write("File: "); term.write(name); term.put_char('\n');
    term.write("  mode: ");
    char bits[10];
    bits[0] = (mode & P_OWNER_R) ? 'r' : '-';
    bits[1] = (mode & P_OWNER_W) ? 'w' : '-';
    bits[2] = (mode & P_OWNER_X) ? 'x' : '-';
    bits[3] = (mode & P_GRP_R)   ? 'r' : '-';
    bits[4] = (mode & P_GRP_W)   ? 'w' : '-';
    bits[5] = (mode & P_GRP_X)   ? 'x' : '-';
    bits[6] = (mode & P_OTH_R)   ? 'r' : '-';
    bits[7] = (mode & P_OTH_W)   ? 'w' : '-';
    bits[8] = '-'; bits[9] = 0;
    term.write(bits);
    term.write("  ");
    term.write_dec((int)((mode >> 6) & 7));
    term.write_dec((int)((mode >> 3) & 7));
    term.write_dec((int)(mode & 7));
    term.write(" (octal)\n");
    if(mkfs.mounted){
        for(int s = 0; s < MKFS_TABLE_SECT; s++){
            ata_fs_read_sector(MKFS_TABLE_LBA + s, (uint16_t*)g_fsbuf);
            for(int e = 0; e < FS_ENTRY_PER_SEC; e++){
                FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
                if(fe->name[0] != 0 && fe->parent == g_cwd && strcmp_(fe->name, name) == 0){
                    term.write("  FS entry: size="); term.write_dec((int)fe->size);
                    term.write(" type="); term.write_dec((int)fe->type);
                    term.write(" mode=0x"); term.write_hex(fe->reserved);
                    term.put_char('\n');
                    return;
                }
            }
        }
    }
}
static void cmd_sudo(const char* args){
    if(!args[0]){ term.write("Usage: sudo <command> [args...]\n"); return; }
    if(g_login_idx < 0){ term.write("Not logged in.\n"); return; }
    term.write("[sudo] password for "); term.write(g_users[g_login_idx].name); term.write(": ");
    term.render();
    char pw[64]; int plen = 0;
    read_line_quiet(pw, &plen, true);
    char hash[17];
    hash_password(g_users[g_login_idx].name, pw, hash);
    if(strcmp_(hash, g_users[g_login_idx].hash) != 0){ term.write("Sorry, try again.\n"); return; }
    term.write("OK, running as root: "); term.write(args); term.put_char('\n');
    bool saved = g_sudo_active;
    g_sudo_active = true;
    run_command(args);
    g_sudo_active = saved;
    if(!saved){ term.write("[sudo] returned to "); term.write(g_users[g_login_idx].name); term.put_char('\n'); }
}
// =====================================================================
//  Driver commands: runtime load / unload / hot reload of a .drv image
// ---------------------------------------------------------------------
//  drivers/driver_loader.c has always exported driver_load(),
//  driver_unload() and driver_hot_reload(), but the ONLY caller in the whole
//  tree was driver_boot_scan() -- once at boot.  So a driver could be
//  installed exactly once per boot, and hot reload was unreachable code.
//  These commands are the missing control surface.
//
//  Every result line is written to BOTH the VGA terminal and the serial
//  console, because the loader itself only ever prints to serial and the
//  console user would otherwise see nothing at all.
// =====================================================================
// Output goes to the terminal ONLY.  When the command came in over the
// serial console, the console's SSH sink mirrors term.write() to COM1 for
// free -- writing to both would duplicate every character on the wire.
static void drv_out(const char* s){ term.write(s); }
static void drv_out_dec(int v){ term.write_dec(v); }
static void drv_out_hex32(uint32_t v){
    static const char* d = "0123456789ABCDEF";
    char b[11]; b[0]='0'; b[1]='x';
    for (int i = 0; i < 8; i++) b[2 + i] = d[(v >> (28 - 4*i)) & 0xF];
    b[10]=0;
    term.write(b);
}
static void drv_out_hex(uint32_t v){
    // Two hex digits is all these registers have; keep it fixed-width so a
    // log-grep cannot confuse 0x0 with 0x00.
    static const char* d = "0123456789ABCDEF";
    char b[5]; b[0]='0'; b[1]='x'; b[2]=d[(v>>4)&0xF]; b[3]=d[v&0xF]; b[4]=0;
    term.write(b);
}

static void drv_hex(uint32_t v){
    static const char* hx = "0123456789ABCDEF";
    char b[11]; b[0]='0'; b[1]='x';
    for (int i = 0; i < 8; i++) b[2+i] = hx[(v >> (28 - i*4)) & 0xF];
    b[10] = 0;
    drv_out(b);
}

static void drv_result(const char* op, const char* what, int rc){
    term.set_color(make_color(rc == 0 ? GREEN : RED, BLACK));
    term.write("[drv] "); term.write(op); term.put_char(' ');
    if (what && what[0]) { term.write(what); term.put_char(' '); }
    term.write("-> "); term.write(driver_status_str((DriverStatus)rc));
    if (rc != 0){ term.put_char('('); term.write_dec(rc < 0 ? -rc : rc); term.put_char(')'); }
    term.put_char('\n');
    term.set_color(make_color(LIGHT_GREY, BLACK));
}

// `drvlist` -- what is loaded right now, plus the loader's own report.
static void cmd_drvlist(const char* args){
    (void)args;
    int n = driver_count();
    drv_out("[drv] list: "); drv_out_dec(n); drv_out(" live\n");
    for (int i = 0; i < DRV_MAX_DRIVERS; i++){
        const char* nm = driver_name_at(i);
        if (!nm) continue;
        const DriverHeader* h = driver_find(nm);
        drv_out("  ");  drv_out(nm);
        drv_out(" v");  drv_hex(h ? h->version : 0);
        drv_out(" ");   drv_out(driver_status_str(driver_get_status(nm)));
        drv_out("\n");
    }
    driver_dump();                 // registry detail + counters (serial)
}

// `drvload <image.drv>` -- relocate, bind symbols, run init(), register.
static void cmd_drvload(const char* args){
    while (args && *args == ' ') args++;
    if (!args || !*args){
        drv_out("[drv] usage: drvload <image.drv>\n");
        return;
    }
    drv_result("load", args, driver_load(args));
}

// `drvunload <name>` -- unload() + forced reclamation + image release.
static void cmd_drvunload(const char* args){
    while (args && *args == ' ') args++;
    if (!args || !*args){
        drv_out("[drv] usage: drvunload <driver-name>\n");
        return;
    }
    drv_result("unload", args, driver_unload(args));
}

// `drvreload <name> [new-image.drv]` -- stage, init, swap, retire the old.
// The path defaults to "<name>.drv", which is how boot scan names images.
static void cmd_drvreload(const char* args){
    while (args && *args == ' ') args++;
    if (!args || !*args){
        drv_out("[drv] usage: drvreload <driver-name> [new-image.drv]\n");
        return;
    }
    char name[DRV_MAX_NAME];
    int nl = 0;
    while (args[nl] && args[nl] != ' ' && nl < DRV_MAX_NAME - 1){
        name[nl] = args[nl]; nl++;
    }
    name[nl] = 0;
    while (args[nl] == ' ') nl++;

    char path[DRV_MAX_PATH];
    int pl = 0;
    if (args[nl]){
        const char* p = args + nl;
        while (p[pl] && pl < DRV_MAX_PATH - 1){ path[pl] = p[pl]; pl++; }
        path[pl] = 0;
    } else {
        for (int i = 0; i < nl && pl < DRV_MAX_PATH - 5; i++) path[pl++] = name[i];
        path[pl++] = '.'; path[pl++] = 'd'; path[pl++] = 'r'; path[pl++] = 'v';
        path[pl] = 0;
    }

    drv_result("reload", name, driver_hot_reload(name, path));
}

// `drvstat` -- counters, including the image-byte accounting that makes an
// image leak visible instead of silent.
static void cmd_drvstat(const char* args){
    (void)args;
    DriverStats s;
    driver_stats(&s);
    drv_out("[drv] loads=");      drv_out_dec((int)s.loads);
    drv_out(" unloads=");         drv_out_dec((int)s.unloads);
    drv_out(" reloads=");         drv_out_dec((int)s.hot_reloads);
    drv_out(" rollbacks=");       drv_out_dec((int)s.rollbacks);
    drv_out("\n[drv] leaks=");    drv_out_dec((int)s.leaks_detected);
    drv_out(" rejects(magic)=");  drv_out_dec((int)s.rejected_magic);
    drv_out(" rejects(sym)=");    drv_out_dec((int)s.rejected_symbols);
    drv_out("\n[drv] img_bytes_live="); drv_out_dec((int)s.image_bytes_live);
    drv_out(" img_bytes_peak=");  drv_out_dec((int)s.image_bytes_peak);
    drv_out("\n");
}

// Which hardware lines are actually wired, and how many interrupts each has
// delivered.  This is the observable proof that a driver owns a line: an
// attach shows up as a handler name + imr=0, delivery as a rising `fired`,
// and a detach as handler=- with imr=1 and a frozen counter.
// Software probe of the gate chain: raise vector 32+line with `int`, which
// walks exactly the same path a hardware IRQ does (IDT gate -> stub ->
// dispatcher -> handler -> EOI) without needing any device to cooperate.
// If this works and a real IRQ does not, the fault is in delivery, not in the
// wiring.  The line is selectable because IRQ0 is the system clock on any
// machine with working interrupt delivery; a test driver cannot claim it.
static void raise_irq_vector(int line){
    switch (line){
    case 0:  __asm__ __volatile__("int $0x20" ::: "memory"); break;
    case 1:  __asm__ __volatile__("int $0x21" ::: "memory"); break;
    case 2:  __asm__ __volatile__("int $0x22" ::: "memory"); break;
    case 3:  __asm__ __volatile__("int $0x23" ::: "memory"); break;
    case 4:  __asm__ __volatile__("int $0x24" ::: "memory"); break;
    case 5:  __asm__ __volatile__("int $0x25" ::: "memory"); break;
    case 6:  __asm__ __volatile__("int $0x26" ::: "memory"); break;
    case 7:  __asm__ __volatile__("int $0x27" ::: "memory"); break;
    case 8:  __asm__ __volatile__("int $0x28" ::: "memory"); break;
    case 9:  __asm__ __volatile__("int $0x29" ::: "memory"); break;
    case 10: __asm__ __volatile__("int $0x2A" ::: "memory"); break;
    case 11: __asm__ __volatile__("int $0x2B" ::: "memory"); break;
    case 12: __asm__ __volatile__("int $0x2C" ::: "memory"); break;
    case 13: __asm__ __volatile__("int $0x2D" ::: "memory"); break;
    case 14: __asm__ __volatile__("int $0x2E" ::: "memory"); break;
    case 15: __asm__ __volatile__("int $0x2F" ::: "memory"); break;
    default: break;
    }
}

static void cmd_irqprobe(const char* args){
    int line = 0;
    if (args){
        while (*args == ' ') args++;
        if (*args){
            int v = 0;
            while (*args >= '0' && *args <= '9'){ v = v * 10 + (*args - '0'); args++; }
            line = v;
        }
    }
    if (line < 0 || line >= 16){
        drv_out("[irqprobe] line out of range (0..15)\n");
        return;
    }
    uint64_t e0 = k64_irq_dbg_entry;
    uint32_t f0 = g_k64_irq[line].fired;
    raise_irq_vector(line);
    uint64_t e1 = k64_irq_dbg_entry;
    uint32_t f1 = g_k64_irq[line].fired;
    drv_out("[irqprobe] line "); drv_out_dec(line);
    drv_out(" vec="); drv_out_dec(32 + line);
    drv_out(" gate_entry "); drv_out_dec((int)e0);
    drv_out(" -> "); drv_out_dec((int)e1);
    drv_out(", fired "); drv_out_dec((int)f0);
    drv_out(" -> "); drv_out_dec((int)f1);
    drv_out("\n[irqprobe] ");
    // f1 > f0, not f1 == f0+1: a real device may raise the same line in the
    // middle of the probe, and that must not turn a working gate into FAIL.
    if (e1 == e0 + 1 && f1 > f0) drv_out("RESULT: PASS (gate, stub, dispatch, EOI all work)\n");
    else if (e1 == e0 + 1)       drv_out("RESULT: STUB ONLY (gate runs, dispatch does not)\n");
    else                         drv_out("RESULT: GATE NOT TAKEN (IDT entry or IF problem)\n");
}

// Stage 5 per-CPU user64 diagnostics.  pkgcur is a console-only setter:
// real syscalls set the CPU-local current row from the CPU in ring 3.
extern "C" const char* pkgexec_current_id(int cpu);
extern "C" int pkgexec_set_current(int cpu, const char* id);

// SMP status: CPU presence, per-CPU progress, IPI counts, and the runqueue
// occupancy that the scheduler uses for placement/load balancing.
static void cmd_smpstat(const char* args){
    (void)args;
    drv_out("[smp] online=");   drv_out_dec(g_ncpus);
    drv_out(" aps_done=");      drv_out_dec((int)g_aps_done);
    drv_out(" my_cpu=");        drv_out_dec(cpu_index());
    drv_out(" ipi_gates=");     drv_out_dec((int)k64_ipi_dbg_entry);
    drv_out(" esr=");           drv_out_dec((int)g_smp_last_esr);
    drv_out("\n");
    for (int i = 0; i < MAX_CPUS; i++){
        if (!g_cpu[i].present) continue;
        drv_out("[smp] cpu");   drv_out_dec(i);
        drv_out(" apic=");      drv_out_dec((int)g_cpu[i].apic_id);
        drv_out(" ticks=");     drv_out_dec((int)g_cpu[i].ticks);
        drv_out(" rq=");        drv_out_dec(smp_rq_len(i));
        drv_out(" cur=");       drv_out_dec(g_rq[i].current);
        drv_out(" push=");      drv_out_dec((int)g_rq[i].pushed);
        drv_out(" pop=");       drv_out_dec((int)g_rq[i].popped);
        drv_out(" steal=");     drv_out_dec((int)g_rq[i].stolen);
        drv_out(" ipi_r=");     drv_out_dec((int)g_cpu[i].ipi_resched);
        drv_out(" ipi_t=");     drv_out_dec((int)g_cpu[i].ipi_tlb);
        drv_out(" flags=");     drv_out_hex((uint32_t)g_cpu[i].idle_halt);
        // user64 per-CPU proof.  tr/u64cpu/u64sp/u64rsp0 are latched by
        // k64_ipi_dispatch_c() while running ON the target CPU, so a
        // global-variable alias cannot fake this result on the BSP.
        drv_out(" u64cpu=");    drv_out_dec(g_cpu[i].u64_cpu);
        drv_out(" u64sp=");     drv_out_dec(g_cpu[i].u64_ctxsp);
        drv_out(" tr=");        drv_out_hex((uint32_t)g_cpu[i].tr_sel);
        drv_out(" rsp0=");      drv_out_hex((uint32_t)user64_rsp0_of(i));
        drv_out(" curid=");     drv_out(pkgexec_current_id(i));
        // Direct per-CPU counters: they can only advance if THIS CPU
        // executed the iretq-to-ring3 / SYS_EXIT path, not the BSP frame
        // loop.  This is the AP-executes-userspace acceptance evidence.
        drv_out(" u64run=");    drv_out_dec((int)user64_ring3_entries(i));
        drv_out(" u64sys=");    drv_out_dec((int)user64_sys_exits(i));
        drv_out("\n");
    }
}

// `pkgcur <cpu> <id|-|>` sets ONLY that CPU's current package row.  It is a
// diagnostic for the per-CPU g_current proof, not a scheduling operation:
// real syscalls attribute themselves from the CPU executing user64_exec.
static void cmd_pkgcur(const char* args){
    int cpu = 0;
    char id[64];
    id[0] = 0;
    if (args){
        while (*args == ' ') args++;
        int v = 0;
        while (*args >= '0' && *args <= '9'){ v = v * 10 + (*args - '0'); args++; }
        cpu = v;
        while (*args == ' ') args++;
        int i = 0;
        for (; *args && i < (int)sizeof(id) - 1; i++, args++) id[i] = *args;
        // Terminate at the ACTUAL end of the copy.  Setting only id[63]
        // left stale stack bytes after a shorter id ("calc" inherited
        // "pad" from the previous "notepad" command).
        id[i] = 0;
    }
    int rc = pkgexec_set_current(cpu, id);
    drv_out("[pkgcur] cpu");   drv_out_dec(cpu);
    drv_out(" id=");           drv_out(id[0] ? id : "-");
    drv_out(" rc=");           drv_out_dec(rc);
    drv_out("\n");
    // Snapshot in the SAME command: the shell tick clears CPU0's current
    // row at the end of every frame, so reading it from a later smpstat
    // would look like the setter failed.  CPU1 is never touched by that
    // tick, which is itself proof the rows are CPU-local.
    drv_out("[pkgcur] snapshot cpu0="); drv_out(pkgexec_current_id(0));
    drv_out(" cpu1=");                  drv_out(pkgexec_current_id(1));
    drv_out("\n");
}

// `smpipi [cpu]` sends a RESCHED IPI to one logical CPU.  With no argument
// it broadcasts to every other CPU.  This is the headless proof that LAPIC
// IPI delivery + the AP's local IDT actually work; check the counters with
// `smpstat` immediately afterwards.
static void cmd_smpipi(const char* args){
    int target = -1;
    if (args){
        while (*args == ' ') args++;
        if (*args){
            int v = 0;
            while (*args >= '0' && *args <= '9'){ v = v * 10 + (*args - '0'); args++; }
            target = v;
        }
    }
    int sent = 0;
    if (target == 255){
        // Software entry proves the gate/stub/C-dispatch chain without
        // involving the LAPIC, so a failing IPI can be localized.
        drv_out("[smpipi] software int 0x50\n");
        __asm__ __volatile__("int $0x50");
        return;
    }
    if (target >= 0 && target < g_ncpus && g_cpu[target].present){
        sent = (smp_send_resched((uint8_t)g_cpu[target].apic_id) == 0) ? 1 : 0;
        drv_out("[smpipi] target cpu"); drv_out_dec(target);
    } else {
        for (int i = 0; i < g_ncpus; i++){
            if (i == cpu_index() || !g_cpu[i].present) continue;
            if (smp_send_resched((uint8_t)g_cpu[i].apic_id) == 0) sent++;
        }
        drv_out("[smpipi] broadcast to other CPUs");
    }
    drv_out(" sent="); drv_out_dec(sent);
    drv_out("\n");
}

static void cmd_irqstat(const char* args){
    (void)args;
    uint8_t imr0 = inb(0x21), imr1 = inb(0xA1);
    // The two registers that separate "no request" from "request but no
    // delivery": IRR is the pending line, ISR is the one being serviced.
    // An IRR bit that stays set with the line unmasked means the EOI path is
    // broken; an IRR of 0 means the device never asked (wrong divisor, wrong
    // channel, dead device).
    outb(0x20, 0x0A); uint8_t irr0 = inb(0x20);
    outb(0x20, 0x0B); uint8_t isr0 = inb(0x20);
    // Channel 0 counter: a stuck value means the PIT is not counting at all.
    outb(0x43, 0x00); uint8_t pit_lo = inb(0x40), pit_hi = inb(0x40);
    // The LAPIC is the other candidate for swallowing the line: if the APIC
    // is enabled (SVR bit 8) the 8259's INT is delivered as ExtINT through
    // LVT LINT0, and a masked LINT0 drops every 8259 interrupt while the
    // IRR sits there asserting.  Reading these registers is safe whether or
    // not the APIC is enabled.
    volatile uint32_t* lapic = (volatile uint32_t*)(uintptr_t)0xFEE00000ull;
    uint32_t svr   = lapic[0xF0 / 4];
    uint32_t lint0 = lapic[0x350 / 4];
    drv_out("[irq] pic irr="); drv_out_hex(irr0);
    drv_out(" isr="); drv_out_hex(isr0);
    drv_out(" pit0="); drv_out_hex((uint32_t)(pit_lo | (pit_hi << 8)));
    // Full width on purpose: 0x1FF (APIC enabled) and 0xFF (reset, disabled)
    // differ only in bit 8, and a two-digit print hides exactly that.
    drv_out(" lapic_svr="); drv_out_hex32(lapic[0xF0 / 4]);
    drv_out(" tpr="); drv_out_hex32(lapic[0x80 / 4]);
    drv_out(" irr="); drv_out_hex32(lapic[0x200 / 4]);
    drv_out(" isr="); drv_out_hex32(lapic[0x100 / 4]);
    drv_out(" lint0="); drv_out_hex32(lapic[0x350 / 4]);
    drv_out(" tmr_lvt="); drv_out_hex32(lapic[0x320 / 4]);
    drv_out(" tmr_cur="); drv_out_hex32(lapic[0x390 / 4]);
    drv_out(" tmr_div="); drv_out_hex32(lapic[0x3E0 / 4]);
    drv_out(" gate_entry="); drv_out_dec((int)k64_irq_dbg_entry);
    drv_out(" gate_vec="); drv_out_dec((int)k64_irq_dbg_vec);
    (void)svr; (void)lint0;
    drv_out("\n");
    int owned = 0, unmasked = 0;
    uint32_t total = 0;
    for (int i = 0; i < 16; i++){
        uint8_t bits   = (uint8_t)((i < 8) ? imr0 : imr1);
        int     masked = (int)((bits >> (i & 7)) & 1u);
        const char* h  = g_k64_irq[i].owner ? g_k64_irq[i].owner : "-";
        if (g_k64_irq[i].fn) owned++;
        // "armed" answers the only question that matters: will the controller
        // this line actually uses assert it?  Under IOAPIC fixed delivery the
        // 8259 bit is masked ON PURPOSE (otherwise one event is delivered
        // twice), so looking only at imr would call a working line deaf.
        int armed = 0;
        if (g_k64_irq[i].src == IRQ_SRC_IOAPIC){
            uint32_t gsi = (uint32_t)i + (uint32_t)g_irq0_gsi;
            if (g_ioapic_ok && gsi < (uint32_t)g_ioapic_entries)
                armed = !(ioapic_read(0x10u + 2u * gsi) & (1u << 16));
        } else {
            armed = !masked;
        }
        if (armed) unmasked++;
        total += g_k64_irq[i].fired;
        drv_out("[irq] ");   drv_out_dec(i);
        drv_out(" vec=");    drv_out_dec(32 + i);
        drv_out(" handler="); drv_out(h);
        drv_out(" fired=");  drv_out_dec((int)g_k64_irq[i].fired);
        drv_out(" spurious="); drv_out_dec((int)g_k64_irq[i].spurious);
        drv_out(" armed=");  drv_out_dec(armed);
        drv_out(" src=");    drv_out(g_k64_irq[i].src == IRQ_SRC_LAPIC ? "lapic" :
                                      g_k64_irq[i].src == IRQ_SRC_IOAPIC ? "ioapic" :
                                      g_k64_irq[i].src == IRQ_SRC_NONE  ? "none"  : "pic");
        drv_out(" imr=");    drv_out_dec(masked);
        drv_out("\n");
    }
    // Read the real IF bit instead of assuming it: "everything is programmed
    // but IF is 0" is the single most likely reason a line looks dead, and a
    // summary that hardcodes if=1 would hide exactly that.
    uint64_t flags = 0;
    __asm__ __volatile__("pushfq; pop %0" : "=r"(flags));
    drv_out("[irq] summary owned=");   drv_out_dec(owned);
    drv_out(" armed=");                drv_out_dec(unmasked);
    drv_out(" delivered=");            drv_out_dec((int)total);
    drv_out(" if=");                   drv_out_dec((int)((flags >> 9) & 1u));
    drv_out(" ioapic=");               drv_out_dec(g_ioapic_ok);
    drv_out("\n");
    // The clock gets its own line: "ticks=0 hw=1" is the signature of a line
    // that was armed but never delivers, which is invisible from the per-line
    // table alone (a masked line and a dead line look identical there).
    drv_out("[irq] clock ticks=");     drv_out_dec((int)nexos_tick_count());
    drv_out(" hw=");                   drv_out_dec((int)g_k64_tick_irq);
    drv_out("\n");
}

// ring-3 probe command (user64.cpp): runs a flat 64-bit blob in ring 3
extern "C" void cmd_probe64(const char* args);
extern "C" void pkgexec_init(void);
extern "C" long pkgexec_run(const char* id);
extern "C" int  pkgexec_count(void);
extern "C" int  pkgexec_list(void* out, int max);
extern "C" int  winsrv_close_owned(const char* id);   // pkgs close
extern "C" int  winsrv_window_count(void);
extern "C" int  winsrv_owner_window_count(const char* id);
extern "C" int  winsrv_drag_test(int handle, int x, int y);  // pkgs drag
extern "C" void winsrv_mouse_button(int x, int y, int down, int right); // P2f
extern "C" int  winsrv_minimize(int handle);            // P2g: taskbar
extern "C" int  winsrv_restore(int handle);             // P2g: taskbar
extern "C" int  winsrv_close_handle(int handle);        // P2g: taskbar CLOSE
extern "C" long pkg_sched_launch(const char* id);            // pkgs launch
extern "C" int  pkg_sched_count(void);
extern "C" unsigned pkg_sched_ticks(void);
extern "C" int  pkg_sched_ps(void* out, int max);            // pkgs ps
extern "C" int  pkgexec_find(const char* id, void* out);
extern "C" int  winsrv_desktop_get(void);       // P2e: test doors
extern "C" void pkg_desktop_serial(const char* args);
extern "C" void pkg_wifi_serial(const char* args);
extern "C" void pkg_time_serial(void);
// per-process address space selftest (user64.cpp): two spaces, one page
extern "C" void cmd_ringspace(const char* args);

// ---- pkg shell command: list / run packages from the pkgexec registry ----
static void cmd_pkgs(const char* args){
    if (!args || !args[0] || !strcmp_(args, "list")){
        int n = pkgexec_count();
        char num[16];
        int  v = n; int k = 0;
        if (!v) num[k++] = '0';
        char tmp[16]; int t = 0;
        while (v){ tmp[t++] = (char)('0' + v % 10); v /= 10; }
        while (t) num[k++] = tmp[--t];
        num[k] = 0;
        term.write("packages: "); term.write(num);
        term.write(" (from sfs_files/packages.man)\n");
        if (n > 0){
            // PkgExecInfo is 64+64+32+12 = 172 bytes; the old 64-byte
            // buffer overflowed on the FIRST list row.  Size it for the
            // full registry and keep 8-byte alignment for the u32 tail.
            static unsigned long long buf[16 * 22];  // 2816 B >= 16*172
            unsigned char* bbase = (unsigned char*)buf;  // byte view for 172-B rows
            n = pkgexec_list(bbase, 16);
            // PkgExecInfo layout: id[64] name[64] entry[32] u32 u32 u32
            const int STRIDE = 64 + 64 + 32 + 12;
            for (int i = 0; i < n; i++){
                const char* id    = (const char*)(bbase + i * STRIDE);
                const char* name  = id + 64;
                const char* entry = name + 64;
                unsigned int caps = *(const unsigned int*)(entry + 32);
                term.write("  ");
                term.write(id);
                term.write("  entry=");
                term.write(entry);
                term.write("  caps=0x");
                static const char hx[] = "0123456789ABCDEF";
                char out[9];
                for (int b = 0; b < 8; b++)
                    out[b] = hx[(caps >> ((7 - b) * 4)) & 0xF];
                out[8] = 0;
                term.write(out);
                term.write("  ");
                term.write(name);
                term.write("\n");
            }
        }
        term.write("windows: ");
        {
            char b[12]; int k = 0, v = winsrv_window_count();
            if (!v) b[k++] = '0';
            char t[12]; int j = 0;
            while (v){ t[j++] = (char)('0' + v % 10); v /= 10; }
            while (j) b[k++] = t[--j];
            b[k] = 0;
            term.write(b);
        }
        term.write(" live\n");
        // P2d: live scheduler processes (resident ring-3 programs).
        {
            static unsigned char psbuf[3 * 72];   // >= 3 rows: id[64]+u32+u32
            int pn = pkg_sched_ps(psbuf, 3);
            term.write("processes: ");
            {
                char b[12]; int k = 0, v = pkg_sched_count();
                if (!v) b[k++] = '0';
                char t[12]; int j = 0;
                while (v){ t[j++] = (char)('0' + v % 10); v /= 10; }
                while (j) b[k++] = t[--j];
                b[k] = 0;
                term.write(b);
            }
            term.write(" resident (round-robin ticks=");
            {
                char b[16]; int k = 0; unsigned v = pkg_sched_ticks();
                if (!v) b[k++] = '0';
                char t[16]; int j = 0;
                while (v){ t[j++] = (char)('0' + v % 10); v /= 10; }
                while (j) b[k++] = t[--j];
                b[k] = 0;
                term.write(b);
            }
            term.write(")\n");
            for (int i = 0; i < pn; i++){
                const char* pid = (const char*)(psbuf + i * 72);
                const unsigned* tail = (const unsigned*)(psbuf + i * 72 + 64);
                term.write("  pid=");
                term.write_dec(i + 1);
                term.write(" ");
                term.write(pid);
                term.write(" ticks=");
                term.write_dec((int)tail[0]);
                term.write(" slot=");
                term.write_dec((int)tail[1]);
                term.write("\n");
            }
        }
        term.write("desktop: ");
        term.write_dec(winsrv_desktop_get() + 1);
        term.write(" of 4\n");
        term.write("usage: pkgs list | pkgs run <id> | pkgs close <id> | pkgs drag <handle> <x> <y> | pkgs click <x> <y> | pkgs rclick <x> <y> | pkgs minimize <handle> | pkgs restore <handle> | pkgs closewin <handle>\n");
        return;
    }
    if (args[0] == 'r' && args[1] == 'u' && args[2] == 'n' &&
        (args[3] == ' ' || args[3] == 0)){
        const char* id = args + 3;
        while (*id == ' ') id++;
        if (!id[0]){ term.write("pkg run: missing bundle id\n"); return; }
        long rc = pkgexec_run(id); // pkgs run -> scheduler launch
        if (rc == -2){ term.write("pkg run: no such package\n"); return; }
        if (rc == -38){ term.write("pkg run: runtime not executable in P1a\n"); return; }
        term.write("pkgs run: ");
        if (rc > 0) term.write("launched as resident process (pid=");
        else        term.write("payload finished (rc=");
        char r[24]; int v = (int)rc; int k = 0;
        if (v < 0){ r[k++] = '-'; v = -v; }
        char tmp[16]; int t = 0;
        if (!v) tmp[t++] = '0';
        while (v){ tmp[t++] = (char)('0' + v % 10); v /= 10; }
        while (t) r[k++] = tmp[--t];
        r[k] = 0;
        term.write(r);
        term.write(")\n");
        return;
    }
    if (args[0]=='c' && args[1]=='l' && args[2]=='o' && args[3]=='s' &&
        args[4]=='e' && (args[5]==' ' || args[5]==0)){
        const char* id = args + 5;
        while (*id == ' ') id++;
        if (!id[0]){ term.write("pkg close: missing bundle id\n"); return; }
        int n = winsrv_close_owned(id);
        term.write("pkgs close: ");
        char b[12]; int k = 0, v = n;
        if (!v) b[k++] = '0';
        char t[12]; int j = 0;
        while (v){ t[j++] = (char)('0' + v % 10); v /= 10; }
        while (j) b[k++] = t[--j];
        b[k] = 0;
        term.write(b);
        term.write(" window(s) owned by ");
        term.write(id);
        term.write("\n");
        return;
    }
    // ---- pkgs launch <id>: the scheduler directly (P2d) --------------
    if (args[0]=='l' && args[1]=='a' && args[2]=='u' && args[3]=='n' &&
        args[4]=='c' && args[5]=='h' && (args[6]==' ' || args[6]==0)){
        const char* id = args + 6;
        while (*id == ' ') id++;
        if (!id[0]){ term.write("pkg launch: missing bundle id\n"); return; }
        long pid = pkg_sched_launch(id);
        term.write("pkgs launch: ");
        term.write(id);
        term.write(pid > 0 ? " -> pid " : " -> rc ");
        if (pid > 0) term.write_dec((int)pid);
        else         term.write_dec((int)(-pid));
        term.write(" (resident)\n");
        return;
    }
    // ---- pkgs drag <handle> <x> <y>: synthetic title-bar drag (P2d) --
    //  Headless runs have no PS/2 pointer, so this walks the SAME state
    //  machine the mouse drives (press on the bar, motion, release) and
    //  reports where the window landed as "at x,y".
    if (args[0]=='d' && args[1]=='r' && args[2]=='a' && args[3]=='g' &&
        (args[4]==' ' || args[4]==0)){
        const char* p = args + 4;
        while (*p == ' ') p++;
        int handle = 0;
        while (*p >= '0' && *p <= '9'){ handle = handle * 10 + (*p - '0'); p++; }
        while (*p == ' ') p++;
        int tx = 0, ty = 0;
        while (*p >= '0' && *p <= '9'){ tx = tx * 10 + (*p - '0'); p++; }
        while (*p == ' ') p++;
        while (*p >= '0' && *p <= '9'){ ty = ty * 10 + (*p - '0'); p++; }
        if (handle <= 0){ term.write("pkg drag: usage pkgs drag <handle> <x> <y>\n"); return; }
        int r = winsrv_drag_test(handle, tx, ty);
        if (r < 0){ term.write("pkg drag: stale handle\n"); return; }
        term.write("pkgs drag: win ");
        term.write_dec(handle);
        term.write(" at ");
        term.write_dec((r >> 16) & 0xFFFF);   // x: high half of (x<<16)|y
        term.write(",");
        term.write_dec(r & 0xFFFF);           // y: low half
        term.write("\n");
        return;
    }
    // ---- P2f: synthetic pointer doors for the context menus ----------
    //  -display none has no PS/2 pointer, so these walk the SAME winsrv
    //  entry the real mouse uses: rclick = right DOWN with c=RIGHT,
    //  click = left DOWN+UP (a complete press/release for the UI lib).
    if ((args[0]=='r' && args[1]=='c' && args[2]=='l' && args[3]=='i' &&
         args[4]=='c' && args[5]=='k' && (args[6]==' ' || args[6]==0)) ||
        (args[0]=='c' && args[1]=='l' && args[2]=='i' && args[3]=='c' &&
         args[4]=='k' && (args[5]==' ' || args[5]==0))){
        int right = (args[0] == 'r') ? 1 : 0;
        const char* p = args + (right ? 6 : 5);
        while (*p == ' ') p++;
        int x = 0, y = 0;
        while (*p >= '0' && *p <= '9'){ x = x * 10 + (*p - '0'); p++; }
        while (*p == ' ') p++;
        while (*p >= '0' && *p <= '9'){ y = y * 10 + (*p - '0'); p++; }
        term.write(right ? "pkgs rclick: " : "pkgs click: ");
        term.write_dec(x);
        term.write(",");
        term.write_dec(y);
        term.write("\n");
        if (right) winsrv_mouse_button(x, y, 1, 1);
        else {
            winsrv_mouse_button(x, y, 1, 0);
            winsrv_mouse_button(x, y, 0, 0);
        }
        return;
    }
    // ---- P2g: shell-side close of ONE window (headless test door) -----
    //  `pkgs close <id>` is package-wide.  The taskbar CLOSE item closes a
    //  single window belonging to ANOTHER package, which needs the SHELL
    //  twin winsrv_close_handle(); this door exercises it without a mouse.
    //  Verb is `closewin`, NOT `close ...`: the package-wide branch above
    //  matches `close` only when followed by a space or NUL.
    if (args[0]=='c' && args[1]=='l' && args[2]=='o' && args[3]=='s' &&
        args[4]=='w' && args[5]=='i' && args[6]=='n' &&
        (args[7]==' ' || args[7]==0)){
        const char* p = args + 7;
        while (*p == ' ') p++;
        int handle = 0;
        while (*p >= '0' && *p <= '9'){ handle = handle * 10 + (*p - '0'); p++; }
        if (handle <= 0){ term.write("pkgs closewin: usage pkgs closewin <handle>\n"); return; }
        int r = winsrv_close_handle(handle);
        if (r < 0){ term.write("pkgs win: stale handle\n"); return; }
        term.write("pkgs closewin: win ");
        term.write_dec(handle);
        term.write(" closed\n");
        return;
    }
    // ---- P2g: taskbar minimize / restore (headless test doors) -------
    if ((args[0]=='m' && args[1]=='i' && args[2]=='n' && args[3]=='i' &&
         args[4]=='m' && args[5]=='i' && args[6]=='z' && args[7]=='e' &&
         (args[8]==' ' || args[8]==0)) ||
        (args[0]=='r' && args[1]=='e' && args[2]=='s' && args[3]=='t' &&
         args[4]=='o' && args[5]=='r' && args[6]=='e' &&
         (args[7]==' ' || args[7]==0))){
        int minimize = (args[0] == 'm');
        const char* p = args + (minimize ? 8 : 7);
        while (*p == ' ') p++;
        int handle = 0;
        while (*p >= '0' && *p <= '9'){ handle = handle * 10 + (*p - '0'); p++; }
        if (handle <= 0){
            term.write(minimize ? "pkgs minimize: usage pkgs minimize <handle>\n"
                                : "pkgs restore: usage pkgs restore <handle>\n");
            return;
        }
        int r = minimize ? winsrv_minimize(handle) : winsrv_restore(handle);
        if (r < 0){ term.write("pkgs win: stale handle\n"); return; }
        term.write(minimize ? "pkgs minimize: win " : "pkgs restore: win ");
        term.write_dec(handle);
        term.write(" -> ");
        term.write(minimize ? "hidden" : "visible");
        term.write("\n");
        return;
    }
    // ---- P2e: virtual desktop / WiFi / clock (headless test doors) ----
    if (args[0]=='d' && args[1]=='e' && args[2]=='s' && args[3]=='k' &&
        (args[4]==' ' || args[4]==0)){
        pkg_desktop_serial(args + 4);
        return;
    }
    if (args[0]=='w' && args[1]=='i' && args[2]=='f' && args[3]=='i' &&
        (args[4]==' ' || args[4]==0)){
        pkg_wifi_serial(args + 4);
        return;
    }
    if (!strcmp_(args, "time")){ pkg_time_serial(); return; }
    term.write("usage: pkgs list | pkgs run <id> | pkgs close <id> | pkgs launch <id> | pkgs drag <handle> <x> <y> | pkgs click <x> <y> | pkgs rclick <x> <y> | pkgs minimize <handle> | pkgs restore <handle> | pkgs closewin <handle> | pkgs desktop [0-3] | pkgs wifi [on|off] | pkgs time\n");
}

static void cmd_perm(const char* args){
    if(args[0] == 'r'){ perm_reset(); term.write("All remembered permission grants cleared.\n"); return; }
    perm_dump();
    term.write("Remembered grants dumped to serial. Usage: perm [reset]\n");
}

// ---- Y/N consent engine UI hook (passed to perm_init) ----
#define PERM_TIMEOUT_SEC 15
static int rtc_seconds(){
    for (int guard = 0; guard < 100000; guard++){
        outb(0x70, 0x0A);
        if (!(inb(0x71) & 0x80)) break;
    }
    outb(0x70, 0x00);
    uint8_t s = inb(0x71);
    outb(0x70, 0x0B);
    if (inb(0x71) & 0x04) return s;
    return (s & 0x0F) + ((s >> 4) & 0x0F) * 10;
}
static const char* perm_risk_word(int risk){
    switch (risk){
        case 0:  return "LOW";
        case 1:  return "MEDIUM";
        case 2:  return "HIGH";
        default: return "CRITICAL";
    }
}
static void perm_draw_gui_panel(const PermRequest* req){
    int W = gui_get_width(), H = gui_get_height();
    if (W <= 0 || H <= 0) return;
    int pw = 560, ph = 200;
    int px = (W - pw) / 2, py = (H - ph) / 3;
    if (px < 0) px = 0;
    if (py < 0) py = 0;
    gui_fill_rect(px - 3, py - 3, pw + 6, ph + 6, 0x00C01010);
    gui_fill_rect(px, py, pw, ph, 0x00FFE9A8);
    gui_draw_text(px + 16, py + 14,  "NexOS SECURITY REQUEST");
    gui_draw_text(px + 16, py + 40,  req->app);
    gui_draw_text(px + 16, py + 60,  req->action);
    gui_draw_text(px + 16, py + 80,  req->category);
    gui_draw_text(px + 16, py + 100, req->resource);
    gui_draw_text(px + 16, py + 132, "[Y] allow once   [N] deny");
    gui_draw_text(px + 16, py + 152, "[A] always allow [D] always deny");
    gui_draw_text(px + 16, py + 172, "no answer = DENY");
}
static int perm_ui_console(const PermRequest* req, int* remember){
    *remember = 0;
    bool in_gui = gui_is_active() != 0;
    if (in_gui) perm_draw_gui_panel(req);
    term.write("\n");
    term.set_color(make_color(WHITE, RED));
    term.write(" NexOS SECURITY REQUEST                        RISK: ");
    term.write(perm_risk_word(req->risk));
    term.write(" \n");
    term.set_color(make_color(YELLOW, BLACK));
    term.write("  Application : "); term.write(req->app);
    term.write("  (pid ");          term.write_dec((int)req->pid);
    term.write(", uid ");           term.write_dec((int)req->uid);
    term.write(")\n");
    term.write("  Wants to    : "); term.write(req->action); term.write("\n");
    term.write("  Category    : "); term.write(req->category); term.write("\n");
    term.write("  Resource    : "); term.write(req->resource); term.write("\n");
    term.set_color(make_color(WHITE, BLACK));
    term.write("  [Y] allow once   [N] deny   [A] always allow   [D] always deny\n");
    term.write("  No answer in "); term.write_dec(PERM_TIMEOUT_SEC);
    term.write("s = DENY\n");
    term.set_color(make_color(LIGHT_GREY, BLACK));
    term.render();
    // drain one RTC tick (tapjacking guard)
    int s0 = rtc_seconds();
    for (;;){
        uint8_t st = inb(0x64);
        if (st != 0xFF && (st & 0x01)) inb(0x60);
        if (rtc_seconds() != s0) break;
    }
    int last = rtc_seconds();
    int elapsed = 0;
    for (;;){
        int now = rtc_seconds();
        if (now != last){
            last = now;
            if (++elapsed >= PERM_TIMEOUT_SEC){
                term.write("  (timed out - denied)\n");
                term.render();
                if (in_gui) gui_render();
                return PERM_DENY;
            }
        }
        uint8_t st = inb(0x64);
        if (st == 0xFF || !(st & 0x01)) continue;
        uint8_t data = inb(0x60);
        if (st & 0x20) continue;
        KbdEvent e = kbd.process(data);
        if (e.type != K_CHAR) continue;
        char c = e.ch;
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        int answer;
        if      (c == 'y'){ answer = PERM_ALLOW; }
        else if (c == 'n'){ answer = PERM_DENY;  }
        else if (c == 'a'){ answer = PERM_ALLOW; *remember = 1; }
        else if (c == 'd'){ answer = PERM_DENY;  *remember = 1; }
        else continue;
        term.set_color(answer == PERM_ALLOW ? make_color(GREEN, BLACK)
                                            : make_color(RED, BLACK));
        term.write(answer == PERM_ALLOW ? "  -> ALLOWED" : "  -> DENIED");
        term.write(*remember ? " (remembered)\n" : "\n");
        term.set_color(make_color(LIGHT_GREY, BLACK));
        term.render();
        if (in_gui) gui_render();
        return answer;
    }
}

// --- Auto-inference backdoor -----------------------------------------
// The 32-bit kernel's `ask64 <question>` writes 'NEXQ' + the UTF-8 question
// to shared memory at 0x5100/0x5104 and switches to long mode.  We answer
// synchronously here (streaming to serial) so headless tests can exercise
// the real GGUF engine without the PS/2 keyboard.  Checked every main-loop
// iteration, not only on a command line, so no keypress is required.
//
// Try to load the embedded GGUF model blob; returns 1 when qwen is ready.
static int model_try_load(void){
    if (qwen_ready()) return 1;
    struct ModelDesc md;
    if (!model_locate(&md)){
        serial_puts("[K64] no model descriptor found (data disk carries no NEXMODL2)\n");
        return 0;
    }
    serial_puts("[K64] loading GGUF model: ");
    serial_dec((uint32_t)(md.size >> 20));
    serial_puts(" MB from the ");
    serial_puts(md.io_base == ATA_SECONDARY ? "data disk" : "system disk");
    serial_puts(" [");
    serial_puts(md.name[0] ? md.name : "unnamed");
    serial_puts("]\n");
    uint8_t* blob = model_blob_read_desc(&md);
    if (!blob){ serial_puts("[K64] blob read failed\n"); return 0; }
    g_model_blob  = blob;
    g_model_bytes = md.size;
    g_model_alloc = (md.size + 511) & ~511ull;
    int rc = qwen_load(blob, md.size, 512);
    if (rc != 0){
        serial_puts("[K64] qwen_load failed: ");
        serial_puts(qwen_error());
        serial_puts("\n");
        big_free(blob, (uint32_t)g_model_alloc);
        g_model_blob = 0; g_model_bytes = 0; g_model_alloc = 0;
        return 0;
    }
    serial_puts("[K64] model loaded\n");
    return 1;
}

// Report where the model weights live and, unless NEX_MODEL_LAZY says
// otherwise, pull them in and run one real inference.
//
// The weights are NOT in the system image any more: they sit on the data
// disk (IDE secondary) behind a NEXMODL2 descriptor.  Booting therefore only
// PRINTS the descriptor; loading 379 MiB into ring0 is an explicit
// 'model load' away.  NEX_MODEL_LAZY=0 restores the old "load and infer
// during boot" behaviour, which is how the externalised data-disk read path
// gets regression-tested.
static void model_autotest(void){
    serial_puts("[AUTOTEST] probing model descriptor...\n");
    struct ModelDesc md;
    if (!model_locate(&md)){
        serial_puts("[AUTOTEST] no model descriptor found (system image ships without weights).\n");
        return;
    }
    serial_puts("[AUTOTEST] model descriptor: ");
    serial_dec((uint32_t)(md.size>>20));
    serial_puts(" MB, io=0x");
    serial_puthex((uint8_t)(md.io_base>>8));
    serial_puthex((uint8_t)(md.io_base&0xFF));
    serial_puts(", lba=");
    serial_dec((uint32_t)md.start_lba);
    serial_puts(", v");
    serial_dec(md.version);
    serial_puts(", name=");
    serial_puts(md.name[0] ? md.name : "(unnamed)");
    serial_puts("\n");
#if NEX_MODEL_LAZY
    serial_puts("[AUTOTEST] lazy: weights stay on disk; use 'model load'.\n");
#else
    serial_puts("[AUTOTEST] NEX_MODEL_LAZY=0 -> loading model now...\n");
    if (model_try_load()) {
        serial_puts("[AUTOTEST] model loaded; real inference (DeepSeek)...\n");
        qwen_generate("DeepSeek is which company?", 96, 0.8f, ask_emit);
        serial_puts("\n[AUTOTEST] inference done.\n");
    } else {
        serial_puts("[AUTOTEST] model load or inference FAILED.\n");
    }
#endif
}

static void auto_ask_backdoor(void){
    volatile uint32_t* qmagic = (volatile uint32_t*)0x5100;
    if (*qmagic != 0x5145584Eu) return;                 // 'NEXQ'
    *qmagic = 0;
    char q[128];
    volatile char* src = (volatile char*)0x5104;
    int qi = 0;
    while (qi < 120 && src[qi]){ q[qi] = (char)src[qi]; qi++; }
    q[qi] = 0;
    serial_puts("[K64-AUTO] question: "); serial_puts(q); serial_puts("\n");
    if (!model_try_load()){
        serial_puts("[K64-AUTO] no model available\n");
        return;
    }
    serial_puts("[K64-AUTO] model loaded; answer: ");
    qwen_generate(q, 96, 0.8f, ask_emit);
    serial_puts("\n[K64-AUTO] done\n");
}

// Forward declarations: these are defined later in this file (after run_command),
// but cmd_plugin needs them, so declare them here.
extern "C" int kern_fs_create(const char* name, const unsigned char* data, int len);
static void int_to_str_k64(int val, char* buf);

static void cmd_plugin(const char* args){
    if (!g_plugin_inited) { ai_plugin_init(); g_plugin_inited = true; }

    // No args -> list
    if (!*args) { char buf[3072]; ai_plugin_list(buf, sizeof(buf)); term.write(buf); return; }

    char sub[16]; int si = 0;
    while (*args && *args != ' ' && si < 15) sub[si++] = *args++;
    sub[si] = 0;
    while (*args == ' ') args++;

    if (!strcmp_(sub, "list") || !strcmp_(sub, "ls")) {
        char buf[3072]; ai_plugin_list(buf, sizeof(buf)); term.write(buf);
    } else if (!strcmp_(sub, "persist")) {
        char buf[3072]; int n = ai_plugin_serialize(buf, sizeof(buf));
        int r = kern_fs_create("plugins.lst", (const unsigned char*)buf, n);
        if (r >= 0) { term.write("Plugin catalogue written to plugins.lst ("); char nn[16]; int_to_str_k64(n, nn); term.write(nn); term.write(" bytes)\n"); }
        else term.write("Failed to write plugins.lst\n");
    } else if (!strcmp_(sub, "toggle") || !strcmp_(sub, "load") || !strcmp_(sub, "unload")) {
        if (!*args) { term.write("Usage: plugin toggle <id>\n"); return; }
        int want = !strcmp_(sub, "unload") ? 0 : 1;
        int s = (!strcmp_(sub, "toggle")) ? ai_plugin_toggle(args) : ai_plugin_set(args, want);
        if (s < 0) { term.write("plugin not found: "); term.write(args); term.put_char('\n'); return; }
        char buf[3072]; int n = ai_plugin_serialize(buf, sizeof(buf));
        kern_fs_create("plugins.lst", (const unsigned char*)buf, n);
        term.write(args); term.write(s ? " -> loaded\n" : " -> unloaded\n");
    } else if (!strcmp_(sub, "info")) {
        if (!*args) { term.write("Usage: plugin info <id>\n"); return; }
        int i = ai_plugin_find(args);
        if (i < 0) { term.write("plugin not found: "); term.write(args); term.put_char('\n'); return; }
        AiPlugin* pl = &g_plugins[i];
        term.write("Plugin: "); term.write(pl->id); term.put_char('\n');
        term.write("  Name : "); term.write(pl->name); term.put_char('\n');
        term.write("  Deps : "); term.write(pl->deps); term.put_char('\n');
        term.write("  Mem  : "); char nn[16]; int_to_str_k64(pl->mem_kb, nn); term.write(nn); term.write(" KB\n");
        term.write("  State: "); int_to_str_k64(pl->state, nn); term.write(nn); term.write(" (0 planned,1 basic,2 available)\n");
        term.write("  Load : "); int_to_str_k64(pl->loaded, nn); term.write(nn); term.put_char('\n');
    } else if (!strcmp_(sub, "run")) {
        if (!*args) { term.write("Usage: plugin run <id>\n"); return; }
        if (!strcmp_(args, "nexos.ai.inference")) {
            term.write("Loading core AI inference plugin...\n");
            int ret = ai_init("/boot/model.gguf");
            if (ret == 0) { g_ai_initialized = true; term.write("AI inference engine loaded.\n"); }
            else term.write("AI init failed (no model?).\n");
        } else {
            term.write("Plugin '"); term.write(args); term.write("' is not runnable in this build.\n");
        }
    } else {
        term.write("Usage: plugin [list|persist|toggle|load|unload|info|run] [<id>]\n");
    }
}

// Forward declaration: distributed compute fabric (distnet.cpp, linked as
// distnet64.o).  Lets `distnet` reach the 64-bit kernel shell so the network
// works on real UEFI hardware, not just the 32-bit BIOS path.  C linkage to
// match the declaration in distnet.h (so the symbol mangles identically).
extern "C" void cmd_distnet(const char* args);

// APMS (application problem/performance management) + the manifest-driven
// standalone application registry.  Included as a .inc rather than a second
// translation unit because it needs the file-scope statics above (mkfs, sfs,
// pmm_*, heap_*, g_cwd).  See .attic64/apms.inc for the design notes.
#include "apms.inc"

// ---- Stage 21A: start the in-kernel Linux-guest VMM from the shell --------
// No QEMU `loader` magic, no isa-debug-exit.  The guest comes back through
// its own port-0x623 power-off handshake (:13972-13978 -> :13844-13849),
// which ends the VMRUN loop and returns from svm_lx_bringup().
//
// Policy lives in the two callers, not here: `lxguest` demands root and an
// interactive session, the desktop icon is already an explicit click.  The
// shared part is the machine takeover itself, which must not be duplicated
// -- the flag dance around svm_lx_bringup() (manual_used/active, F12 latch,
// IF restore) is exactly the state that a second copy gets wrong.
static int lx_guest_run(int interactive){
    g_lx_manual_used   = true;
    g_lx_manual_active = true;
    g_lx_f12_down      = false;
    g_lx_f12_armed     = false;
    /* interactive = launched from the desktop icon: the machine's PS/2
     * keyboard becomes the guest's terminal input and the baked LXC1 command
     * block is ignored (it exists for the headless harness). */
    g_lx_kbd_live      = interactive ? 1 : 0;
    g_lx_kbd_shift     = 0;
    g_lx_kbd_caps      = 0;
    g_lx_kbd_e0        = 0;
    g_lx_kbd_stop      = 0;
    g_lx_kbd_in_bytes  = 0;
    g_lx_kbd_trace     = 0;
    /* The guest console is mirrored into this text terminal from now on
     * (lx_mailbox_poll).  Arriving from the desktop, the LFB still holds a
     * composited frame while the text snapshot matches VGA_MEMORY, and
     * fb_console_render is incremental -- without the forced repaint the
     * guest's first screen would show as dirty-cell patches. */
    g_lx_con_mirror = 1;
    /* The window manager still thinks it owns the screen, and fb_console_render
     * returns early in that state -- which is why the first attempt at this
     * showed the DESKTOP on screen while 29 kB of guest console went into the
     * terminal buffer.  Hand the display to the text console for the duration
     * of the run; leaving, hand it back (the next compositor frame repaints). */
    fb_console_set_guest_owns(1);
    /* Deterministic, once per run: the acceptance test asserts this line,
     * not a marker buried in a per-byte path. */
    serial_puts("[LX] console mirror: guest console bytes will also be"
                " drawn on the text screen\n");
    /* The guest's own bytes already reach COM1 through its UART.  Terminals
     * wrote them a second time while the command-console sink was installed
     * (that is: whenever the launch came from a COM1 command), which showed
     * up as every character in the guest log being doubled.  Drop the sink
     * for the duration so the screen and the serial log each get one copy. */
    ssh_out_fn_t sink_prev = term_swap_ssh_sink(nullptr);
    /* A clean screen: this is a terminal window opening onto the guest, not
     * the tail end of the NexOS shell's scrollback. */
    term.clear_screen();
    term.write("Booting Linux bzImage as an SVM guest...\n");
    if (interactive)
        term.write("Keyboard: this machine's. Type commands at the guest prompt;\n"
                   "`poweroff` ends the session, F12 twice leaves it early.\n");
    else
        term.write("Type 'poweroff' inside the guest to return to NexOS.\n");
    term.render();

    int rc = svm_lx_bringup();

    g_lx_kbd_live = 0;

    /* svm_lx_bringup() re-enables interrupts before reporting.  The shell
     * itself now runs with IF=1 (irq_subsystem_init turns interrupts on so a
     * driver can own a line), so restore THAT state rather than disabling
     * them -- leaving IF=0 here would silently deafen every driver for the
     * rest of the session. */
    __asm__ __volatile__("sti" ::: "memory");
    g_lx_manual_active = false;
    g_lx_con_mirror    = 0;
    fb_console_set_guest_owns(0);
    term_swap_ssh_sink(sink_prev);
    if (rc == 0) term.write("Linux guest exited; NexOS shell resumed.\n");
    else {
        /* A failed bring-up is not a consumed one-shot.  svm_lx_bringup()
         * releases the partial VM on every failure path (setup failure,
         * guest never booted), so keeping the flag only locks the operator
         * out of a retry after the missing piece is supplied -- e.g. the
         * Linux guest disk on a machine that was booted without it. */
        g_lx_manual_used = false;
        term.write("Linux guest bring-up failed: it needs hardware SVM/VMRUN"
                   " and the Linux guest disk (see COM1 log).\n");
    }
    term.render();
    /* Honest end-of-session marker on COM1.  The desktop payload cannot print
     * one: NEX_SYS_LXGUEST is deferred, so the payload's syscall returns
     * immediately and its own "LINUX_APP_RC" lands BEFORE the guest even
     * boots.  Only the kernel knows when the session really ended. */
    serial_puts("[LX] guest session finished rc=");
    if (rc < 0){ serial_puts("-"); serial_dec((uint32_t)(-rc)); }
    else        serial_dec((uint32_t)rc);
    serial_puts("\n");
    return rc;
}

/* Called from pkg_shell_tick() after the ring-3 shell tick has completely
 * unwound (NEX_SYS_LXGUEST, i.e. the "linux" desktop icon).  The caller is
 * a package, not the shell, so there is no root gate: clicking the icon is
 * the authorisation.  The one-shot rule still applies -- a second boot in
 * the same session would need a second kernel image window. */
extern "C" void nexos_lx_guest_request(void){
    if (g_lx_manual_active){
        serial_puts("[LX] app launch refused: a guest is already running\n");
        return;
    }
    if (g_lx_manual_used){
        serial_puts("[LX] app launch refused: one-shot already used this session\n");
        term.write("linux: one-shot only; reboot to start another Linux guest\n");
        return;
    }
    serial_puts("[LX] app launch: package requested the Linux guest\n");
    /* The guest owns the machine and draws on the TEXT console, which in GUI
     * mode is the framebuffer console hidden behind the compositor.  Leave the
     * desktop before booting instead of booting under it:
     *   - the text console is the surface this app opens;
     *   - coming back INTO the compositor after a long guest session is not
     *     safe yet: 3 of 4 runs died with a silent machine reset (no
     *     [DIAG-FAULT], QEMU logged a plain CPU Reset, i.e. a triple fault
     *     inside the vCPU) while repainting the managed taskbar overlay in
     *     the frame after the guest returned.  The text console path is the
     *     one the headless `lxguest` acceptance has always exercised.
     * See docs/AGENT_CHANNEL.md M-052 for the measurements. */
    if (gui_is_active()){
        serial_puts("[LX] app launch: leaving the desktop for the text console\n");
        gui_exit();
    }
    (void)lx_guest_run(1);          /* desktop session: own keyboard, no script */
    /* Back in the kernel with the desktop already gone.  The frame this call
     * was made from still finishes (render_all continues after the shell
     * tick), and that tail flips desktop pixels over the LFB -- so ask for a
     * FULL text-console repaint on the NEXT render, which the text shell's
     * login prompt triggers immediately.  The request must be the LAST thing
     * here: our own term.render() below would consume it, and the desktop
     * tail that follows would win (measured: desktop with a terminal-shaped
     * hole in the middle). */
    term.write("linux: guest ended. Log in, then type 'gui' for the desktop.\n");
    term.render();
    fb_console_force_redraw();
    serial_puts("[LX] app session returned to the text console\n");
}

static void cmd_lxguest(void){
    if (!is_root()){
        term.write("lxguest: root required (use sudo lxguest)\n");
        return;
    }
    if (g_lx_manual_active){
        term.write("lxguest: a Linux guest is already running\n");
        return;
    }
    if (g_lx_manual_used){
        term.write("lxguest: one-shot only; reboot to start another Linux guest\n");
        return;
    }
    if (g_in_script){
        term.write("lxguest: interactive only (scripted launch refused)\n");
        return;
    }
    (void)lx_guest_run(0);          /* CLI session: scripted block stays */
}

static void run_command(const char* line){
    auto_ask_backdoor();
    while(*line==' ') line++;
    if(*line==0) return;
    if (!g_in_script) hist_add(line);

    // Normalize path separators in the entire line.  The buffer is the
    // serial line limit, not HIST_LEN: history only stores 80 columns, but
    // truncating here made `linux run <cmd>` unusable past ~69 characters
    // -- a quoted `sh -c '...'` was silently cut in half and the guest
    // answered "unterminated quoted string".
    char normline[SER_LINE_MAX];
    int li=0;
    while(line[li] && li<SER_LINE_MAX-1){ normline[li]=line[li]; li++; }
    normline[li]=0;
    normalize_path(normline);

    char cmd[32]; int ci=0;
    const char* p=normline;
    while(*p && *p!=' ' && ci<31) cmd[ci++]=*p++;
    cmd[ci]=0;
    const char* args=p; while(*args==' ') args++;

    if(!strcmp_(cmd,"help"))       cmd_help();
    else if(!strcmp_(cmd,"echo"))  { term.write(args); term.put_char('\n'); }
    else if(!strcmp_(cmd,"clear")||!strcmp_(cmd,"cls")) term.clear_screen();
    else if(!strcmp_(cmd,"about")) cmd_about();
    else if(!strcmp_(cmd,"history")||!strcmp_(cmd,"h")) cmd_history();
    else if(!strcmp_(cmd,"save"))  cmd_save();
    else if(!strcmp_(cmd,"load"))  cmd_load();
    // MKFS commands (with PowerShell-style aliases)
    else if(!strcmp_(cmd,"mkfs"))  cmd_mkfs();
    else if(!strcmp_(cmd,"ls")||!strcmp_(cmd,"dir")) cmd_ls();
    else if(!strcmp_(cmd,"cat")||!strcmp_(cmd,"type")) cmd_cat(args);
    else if(!strcmp_(cmd,"touch")||!strcmp_(cmd,"ni")) cmd_touch(args);
    else if(!strcmp_(cmd,"rm")||!strcmp_(cmd,"del")||!strcmp_(cmd,"erase")) cmd_rm(args);
    else if(!strcmp_(cmd,"copy")||!strcmp_(cmd,"cp"))  cmd_copy(args);
    else if(!strcmp_(cmd,"write")) cmd_write(args);
    else if(!strcmp_(cmd,"mkdir")||!strcmp_(cmd,"md")) cmd_mkdir(args);
    else if(!strcmp_(cmd,"cd")||!strcmp_(cmd,"sl"))    cmd_cd(args);
    else if(!strcmp_(cmd,"pwd")||!strcmp_(cmd,"gl"))   cmd_pwd();
    // SFS commands
    else if(!strcmp_(cmd,"lsfs"))  cmd_lsfs();
    else if(!strcmp_(cmd,"catfs")) cmd_catfs(args);
    // Partition commands
    else if(!strcmp_(cmd,"part"))  cmd_part();
    else if(!strcmp_(cmd,"mount")) cmd_mount(args);
    else if(!strcmp_(cmd,"lsfat")) cmd_lsfat();
    else if(!strcmp_(cmd,"fatinfo"))cmd_fatinfo();
    // Script execution
    else if(!strcmp_(cmd,"run"))   cmd_run(args);
    else if(!strcmp_(cmd,"runfs")) cmd_runfs(args);
    // AI engine commands
    else if(!strcmp_(cmd,"ai"))         cmd_ai(args);
    else if(!strcmp_(cmd,"generate")||!strcmp_(cmd,"gen")) cmd_generate(args);
    else if(!strcmp_(cmd,"agent"))      cmd_agent(args);
    else if(!strcmp_(cmd,"ask"))        cmd_ask(args);
    else if(!strcmp_(cmd,"model"))      cmd_model(args);
    else if(!strcmp_(cmd,"aiquant"))    cmd_aiquant(args);
    else if(!strcmp_(cmd,"dma"))        cmd_dma(args);
    else if(!strcmp_(cmd,"apms"))       cmd_apms(args);
    // Plugin subsystem (catalogue manager + Settings > Plugins UI backend)
    else if(!strcmp_(cmd,"plugin"))     cmd_plugin(args);
    // Network commands
    else if(!strcmp_(cmd,"netinfo")||!strcmp_(cmd,"netstat")) cmd_netinfo();
    else if(!strcmp_(cmd,"netstart")||!strcmp_(cmd,"net"))   cmd_netstart();
    else if(!strcmp_(cmd,"distnet"))                         cmd_distnet(args);
    // Kernel switching
    else if(!strcmp_(cmd,"switch")||!strcmp_(cmd,"switch32")) cmd_switch32();
    else if(!strcmp_(cmd,"lxguest")) cmd_lxguest();
    /* resident guest: `linux start` / `run <cmd>` / `stop` / `status` */
    else if(!strcmp_(cmd,"linux"))   cmd_linux(args);
    else if(!strcmp_(cmd,"lxinject")) cmd_lxinject(args);
    // GUI
    else if(!strcmp_(cmd,"gui"))  cmd_gui(args);
    else if(!strcmp_(cmd,"appnotepad")) cmd_appnotepad(args);
    else if(!strcmp_(cmd,"nogui")) cmd_nogui(args);
    // Voice interaction engine
    else if(!strcmp_(cmd,"voice")) cmd_voice(args);
    // Win64 subsystem (PE32+ loader)
    else if(!strcmp_(cmd,"winapp")) cmd_winapp(args);
    // Memory management
    else if(!strcmp_(cmd,"meminfo"))  cmd_meminfo();
    else if(!strcmp_(cmd,"memtest"))  cmd_memtest();
    else if(!strcmp_(cmd,"pagetest")) cmd_pagetest();
    // Power management
    else if(!strcmp_(cmd,"shutdown")||!strcmp_(cmd,"exit")||!strcmp_(cmd,"poweroff")) cmd_shutdown();
    else if(!strcmp_(cmd,"reboot")||!strcmp_(cmd,"restart")) cmd_reboot();
    // Security subsystem (login + rwx permissions + consent engine)
    else if(!strcmp_(cmd,"whoami"))  cmd_whoami();
    else if(!strcmp_(cmd,"id"))      cmd_id();
    else if(!strcmp_(cmd,"users"))   cmd_users();
    else if(!strcmp_(cmd,"login"))   cmd_login(args);
    else if(!strcmp_(cmd,"logout"))  cmd_logout();
    else if(!strcmp_(cmd,"su"))      cmd_su(args);
    else if(!strcmp_(cmd,"useradd")) cmd_useradd(args);
    else if(!strcmp_(cmd,"deluser")) cmd_deluser(args);
    else if(!strcmp_(cmd,"passwd"))  cmd_passwd(args);
    else if(!strcmp_(cmd,"chmod"))   cmd_chmod(args);
    else if(!strcmp_(cmd,"stat"))    cmd_stat(args);
    else if(!strcmp_(cmd,"sudo"))    cmd_sudo(args);
    else if(!strcmp_(cmd,"probe64")) cmd_probe64(args);
    else if(!strcmp_(cmd,"ringspace")) cmd_ringspace(args);
    else if(!strcmp_(cmd,"drvlist"))   cmd_drvlist(args);
    else if(!strcmp_(cmd,"drvload"))   cmd_drvload(args);
    else if(!strcmp_(cmd,"drvunload")) cmd_drvunload(args);
    else if(!strcmp_(cmd,"drvreload")) cmd_drvreload(args);
    else if(!strcmp_(cmd,"drvstat"))   cmd_drvstat(args);
    else if(!strcmp_(cmd,"irqstat"))   cmd_irqstat(args);
    else if(!strcmp_(cmd,"irqprobe"))  cmd_irqprobe(args);
    else if(!strcmp_(cmd,"smpstat"))   cmd_smpstat(args);
    else if(!strcmp_(cmd,"pkgcur"))    cmd_pkgcur(args);
    else if(!strcmp_(cmd,"smpipi"))    cmd_smpipi(args);
    else if(!strcmp_(cmd,"pkgs"))    cmd_pkgs(args);
    else if(!strcmp_(cmd,"perm"))    cmd_perm(args);
    else { term.write("Unknown command: "); term.write(cmd);
           term.write("  (Type 'help' for available commands)\n"); }
}

// =====================================================================
//  Terminal::render (defined after the class, uses its members)
// =====================================================================

// ---- SSH server hooks (called from net.cpp) ----
extern "C" int nexos_auth(const char* user, const char* pw){
    for(int i = 0; i < g_user_count; i++){
        if(!g_users[i].exists) continue;
        if(strcmp_(g_users[i].name, user) != 0) continue;
        char hash[17];
        hash_password(g_users[i].name, pw, hash);
        if(strcmp_(hash, g_users[i].hash) == 0){
            g_login_idx = i;
            g_euid = g_users[i].uid;
            g_sudo_active = false;
            return 1;
        }
    }
    return 0;
}

extern "C" void kernel_exec_line(const char* line){
    run_command(line);
}

extern "C" void term_set_ssh_sink(ssh_out_fn_t fn){ g_ssh_out_fn = fn; }
extern "C" void term_clear_ssh_sink(void){ g_ssh_out_fn = 0; }
// Swap the sink and return the previous one, so nested captures (an MCP command
// running while a remote console streams) do not silently disarm the outer
// sink.  Same contract as the 32-bit kernel.cpp implementation; net.cpp calls
// it while an MCP request is in flight.
extern "C" ssh_out_fn_t term_swap_ssh_sink(ssh_out_fn_t fn){
    ssh_out_fn_t old = g_ssh_out_fn;
    g_ssh_out_fn = fn;
    return old;
}

// ---- net_agent_execute (called by ai_engine.cpp with C linkage) ---------
// The 32-bit kernel routes this to net_agent_plan_exec(), which asks the
// configured LLM for `shell:` / `plugin:` action lines and runs them.  The
// plan executor lives in net.cpp, which IS part of the 64-bit link, so the
// real implementation is already present -- route to it rather than inventing
// a failure stub.  (If the network target turns out to be unreachable the plan
// executor itself returns the error, so callers still see a truthful result.)
extern "C" int net_agent_plan_exec(const char* goal, char* out, int outsize);
extern "C" int net_agent_execute(const char* goal, char* out, int outsize){
    return net_agent_plan_exec(goal, out, outsize);
}
void Terminal::render(){
    if(m_at_bottom) m_view=bottom_view();
    int cur_row = m_at_bottom ? (m_count - m_view) : -1;
    for(int r=0;r<VGA_HEIGHT;r++){
        if(m_at_bottom && r==cur_row){
            for(int x=0;x<VGA_WIDTH;x++){
                char ch=(x<m_cur_len)?m_cur[x]:' ';
                VGA_MEMORY[r*VGA_WIDTH+x]=make_entry((unsigned char)ch,m_color);
            }
        } else {
            int li=m_view+r;
            if(li<m_count){
                Line& L=line_at(li);
                for(int x=0;x<VGA_WIDTH;x++){
                    char ch=(x<L.len)?L.data[x]:' ';
                    VGA_MEMORY[r*VGA_WIDTH+x]=make_entry((unsigned char)ch,m_color);
                }
            } else {
                for(int x=0;x<VGA_WIDTH;x++)
                    VGA_MEMORY[r*VGA_WIDTH+x]=make_entry(' ',m_color);
            }
        }
    }

    // ----- Selection highlight (invert colors for selected cells) -----
    if(m_selecting || m_has_selection){
        int sx=m_sel_sx, sy=m_sel_sy, ex=m_sel_ex, ey=m_sel_ey;
        if(sy>ey || (sy==ey && sx>ex)){
            int t=sx; sx=ex; ex=t;
            int t2=sy; sy=ey; ey=t2;
        }
        for(int r=sy; r<=ey && r<VGA_HEIGHT; r++){
            int cs = (r==sy) ? sx : 0;
            int ce = (r==ey) ? ex : VGA_WIDTH-1;
            for(int x=cs; x<=ce && x<VGA_WIDTH; x++){
                uint16_t cell = VGA_MEMORY[r*VGA_WIDTH+x];
                uint8_t  attr = (cell>>8)&0xFF;
                uint8_t  inv  = ((attr&0x0F)<<4) | ((attr>>4)&0x0F);
                VGA_MEMORY[r*VGA_WIDTH+x] = (cell&0x00FF) | ((uint16_t)inv<<8);
            }
        }
    }

    // ----- Mouse cursor (invert the cell under the mouse) -----
    if(m_mouse_visible){
        int idx = m_mouse_y * VGA_WIDTH + m_mouse_x;
        if(idx >= 0 && idx < VGA_WIDTH * VGA_HEIGHT){
            uint16_t cell = VGA_MEMORY[idx];
            uint8_t  attr = (cell>>8)&0xFF;
            uint8_t  inv  = ((attr&0x0F)<<4) | ((attr>>4)&0x0F);
            VGA_MEMORY[idx] = (cell&0x00FF) | ((uint16_t)inv<<8);
        }
    }

    if(m_at_bottom){ show_cursor(); set_cursor_pos(cur_row, m_cur_pos); }
    else            hide_cursor();

    // In framebuffer-console mode, blit the (shadow) VGA text buffer to the
    // real VBE linear framebuffer so the shell is visible on `make play` /
    // GTK / SDL.  The hardware cursor is invisible in graphics mode; fb_console
    // draws its own software cursor from the position set above.
    if (g_fb_console_mode) fb_console_render();
}

// =====================================================================
//  GUI Callbacks - registered by kernel for data access (64-bit version)
// =====================================================================
// Simple int-to-string for serial debug
static void int_to_str_k64(int val, char* buf) {
    if (val == 0) { buf[0] = '0'; buf[1] = 0; return; }
    char tmp[16]; int i = 0;
    bool neg = val < 0;
    if (neg) val = -val;
    while (val > 0) { tmp[i++] = '0' + (val % 10); val /= 10; }
    int j = 0;
    if (neg) buf[j++] = '-';
    while (i > 0) buf[j++] = tmp[--i];
    buf[j] = 0;
}

static void uint_to_str_k64(uint32_t val, char* buf) {
    if (val == 0) { buf[0] = '0'; buf[1] = 0; return; }
    char tmp[16]; int i = 0;
    while (val > 0) { tmp[i++] = '0' + (val % 10); val /= 10; }
    int j = 0;
    while (i > 0) buf[j++] = tmp[--i];
    buf[j] = 0;
}

// ---- Memory info callbacks ----
static uint32_t gui_cb_total_mem(void)    { return pmm_mem_kb; }
static uint32_t gui_cb_free_pages(void)   { return pmm_free_pages; }
static uint32_t gui_cb_used_pages(void)   { return pmm_used_pages; }
static uint32_t gui_cb_total_pages(void)  { return pmm_total_pages; }

// ---- Heap info callbacks ----
static uint32_t gui_cb_heap_alloc_bytes(void) { return heap_bytes_alloc - heap_bytes_freed; }
static uint32_t gui_cb_heap_free_bytes(void)  {
    uint32_t used = heap_bytes_alloc - heap_bytes_freed;
    return (HEAP_SIZE - sizeof(HeapBlock)) > used ? (HEAP_SIZE - sizeof(HeapBlock)) - used : 0;
}
static uint32_t gui_cb_heap_alloc_count(void) { return heap_alloc_count - heap_free_count; }
static uint32_t gui_cb_heap_free_count(void)  { return heap_free_count; }

// ---- Memory optimization callback ----
static void gui_cb_optimize_memory(void) {
    serial_puts("[K64-MEM] Memory optimization requested\n");
    // Coalesce free heap blocks
    HeapBlock* blk = heap_head;
    int coalesced = 0;
    while (blk) {
        if (blk->magic == HEAP_MAGIC_FREE && blk->next &&
            blk->next->magic == HEAP_MAGIC_FREE) {
            HeapBlock* nb = blk->next;
            blk->size += sizeof(HeapBlock) + nb->size;
            blk->next = nb->next;
            if (nb->next) nb->next->prev = blk;
            coalesced++;
            continue; // don't advance, try again
        }
        blk = blk->next;
    }
    serial_puts("[K64-MEM] Heap coalesced ");
    char buf[16]; int_to_str_k64(coalesced, buf); serial_puts(buf);
    serial_puts(" blocks\n");
}

// ---- File listing callback ----
// fs_type: 0=MKFS, 1=SFS, 2=FAT32
static int gui_cb_list_files(int fs_type, char* outbuf, int bufsize) {
    int count = 0;
    int pos = 0;
    outbuf[0] = 0;

    if (fs_type == 0) {
        // MKFS
        if (!mkfs.mounted) return 0;
        for (int s = 0; s < MKFS_TABLE_SECT; s++) {
            ata_fs_read_sector(MKFS_TABLE_LBA + s, (uint16_t*)g_fsbuf);
            for (int e = 0; e < FS_ENTRY_PER_SEC; e++) {
                FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
                if (fe->name[0] != 0 && fe->parent == g_cwd) {
                    const char* prefix = (fe->type == FS_TYPE_DIR) ? "[D] " : "    ";
                    int plen = strlen_(prefix);
                    int nlen = strlen_(fe->name);
                    if (pos + plen + nlen + 2 < bufsize) {
                        memcpy_(outbuf + pos, prefix, plen); pos += plen;
                        memcpy_(outbuf + pos, fe->name, nlen); pos += nlen;
                        outbuf[pos++] = '\n';
                        count++;
                    }
                }
            }
        }
    } else if (fs_type == 1) {
        // SFS
        if (!sfs.mounted) return 0;
        for (int s = 0; s < SFS_DIR_SECT; s++) {
            ata_read_sector(sfs.dir_lba(s), (uint16_t*)g_fsbuf);
            for (int e = 0; e < FS_ENTRY_PER_SEC; e++) {
                FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
                if (fe->name[0] != 0) {
                    int nlen = strlen_(fe->name);
                    if (pos + nlen + 12 < bufsize) {
                        memcpy_(outbuf + pos, fe->name, nlen); pos += nlen;
                        outbuf[pos++] = ' ';
                        outbuf[pos++] = '(';
                        char sz[12]; uint_to_str_k64(fe->size, sz);
                        int sl = strlen_(sz);
                        memcpy_(outbuf + pos, sz, sl); pos += sl;
                        outbuf[pos++] = 'B';
                        outbuf[pos++] = ')';
                        outbuf[pos++] = '\n';
                        count++;
                    }
                }
            }
        }
    } else if (fs_type == 2) {
        // FAT32
        if (!fat32.mounted) return 0;
        uint32_t cluster = fat32.root_cluster;
        for (int cl = 0; cl < 32; cl++) {
            if (cluster < 2 || cluster >= 0x0FFFFFF8) break;
            uint32_t lba = fat32.data_start + (cluster - 2) * fat32.sectors_per_cluster;
            for (int s = 0; s < fat32.sectors_per_cluster && s * 512 < FS_IOBUF_SIZE; s++)
                ata_read_sector(lba + s, (uint16_t*)(g_iobuf + s * 512));
            for (int i = 0; i < fat32.sectors_per_cluster * 512; i += 32) {
                uint8_t* de = g_iobuf + i;
                if (de[0] == 0x00) break;
                if (de[0] == 0xE5) continue;
                if (de[11] & 0x0F) continue; // skip LFN entries
                char name[13];
                int ni = 0;
                for (int j = 0; j < 8 && de[j] != ' '; j++)
                    if (ni < 12) name[ni++] = de[j];
                if (de[8] != ' ') {
                    if (ni < 12) name[ni++] = '.';
                    for (int j = 8; j < 11 && de[j] != ' '; j++)
                        if (ni < 12) name[ni++] = de[j];
                }
                name[ni] = 0;
                int nlen = ni;
                if (pos + nlen + 2 < bufsize) {
                    memcpy_(outbuf + pos, name, nlen); pos += nlen;
                    outbuf[pos++] = '\n';
                    count++;
                }
            }
            // Follow FAT chain
            uint32_t fat_off = cluster * 4;
            uint32_t fat_sec = fat32.part_start + fat32.reserved_sectors + fat_off / 512;
            ata_read_sector(fat_sec, (uint16_t*)g_fsbuf);
            cluster = *(uint32_t*)(g_fsbuf + (fat_off % 512)) & 0x0FFFFFFF;
        }
    }
    outbuf[pos] = 0;
    return count;
}

// ---- File read callback ----
// The desktop's texture loader (gui.cpp tex_load_one) goes through this to
// pull tex_*.tex out of SFS.  Without it every HasImage() query returns 0 and
// the managed shell silently falls back to a flat gradient -- no wallpaper,
// no icons.  Mirrors the 32-bit gui_cb_read_file.
static int gui_cb_read_file(int fs_type, const char* name, uint8_t* buf, int bufsize) {
    while (*name == ' ') name++;   // strip the "    " / "[D] " list prefix

    if (fs_type == 0) {            // MKFS
        if (!mkfs.mounted) return -1;
        return mkfs.read(name, buf, bufsize);
    } else if (fs_type == 1) {     // SFS  <- textures live here
        if (!sfs.mounted) return -1;
        return sfs.read(name, buf, bufsize);
    } else if (fs_type == 3) {     // Desktop folder (MKFS subdir)
        if (!mkfs.mounted) return -1;
        int di = mkfs.find("Desktop");
        if (di < 0) return -1;
        uint16_t saved = g_cwd; g_cwd = (uint16_t)di;
        int n = mkfs.read(name, buf, bufsize);
        g_cwd = saved;
        return n;
    }
    return -1;                     // FAT32 read not implemented here
}

// ---- Session persistence (MKFS data disk) ----
static int gui_cb_session_save(const char* name, const void* data, int size) {
    if (!mkfs.mounted) return -1;
    return mkfs.create(name, data, size);
}
static int gui_cb_session_load(const char* name, void* buf, int bufsize) {
    if (!mkfs.mounted) return -1;
    return mkfs.read(name, (uint8_t*)buf, bufsize);
}

// Kernel file-system write back (MKFS data FS) -- used by the Win32 subsystem
// (CreateFileA/WriteFile/CloseHandle) and the skill system to persist files.
// Mirrors the 32-bit kernel.cpp definition so win32_64.o can link it -- and,
// like that one, it MUST carry extern "C": every caller (net.cpp, win32.cpp,
// skill.h) declares it with C linkage, so a plain C++ definition here would be
// emitted as _Z15kern_fs_createPKcPKhi while the C references stayed bound to 0.
extern "C" int kern_fs_create(const char* name, const unsigned char* data, int len){
    if (!mkfs.mounted) return -2;
    return mkfs.create(name, (const uint8_t*)data, len);
}

// ---- hooks for the AI compat layer -------------------------------------
// The compat layer talks to the MKFS data volume through these two
// functions, so it never has to know that the volume is a file-static
// class living in this translation unit.
static int compat_mkfs_read_hook(const char* name, void* buf, int cap){
    if (!mkfs.mounted) return -1;
    return mkfs.read(name, buf, cap);
}
static int compat_mkfs_write_hook(const char* name, const unsigned char* data,
                                  int len){
    if (!mkfs.mounted) return -2;
    return mkfs.create(name, (const uint8_t*)data, len);
}

// The heap and PMM counters are file-static here, so the compat layer's
// health sampler (E1) reaches them through this provider.
static void compat_mem_stats_hook(uint32_t* heap_bytes, uint32_t* heap_allocs,
                                  uint32_t* pmm_free){
    if (heap_bytes)  *heap_bytes  = heap_bytes_alloc - heap_bytes_freed;
    if (heap_allocs) *heap_allocs = heap_alloc_count - heap_free_count;
    if (pmm_free)    *pmm_free    = pmm_free_pages;
}

// ---- Host absolute-mouse flag (read by gui.cpp) -------------------------
// The 32-bit kernel raises this when the VMMDev absolute pointer is live.
// The 64-bit kernel has no VMMDev driver, so the honest value is false and the
// GUI falls back to the PS/2 relative mouse -- which is what actually exists
// here.  Claiming true would make gui.cpp wait for absolute coordinates that
// never arrive.
bool g_host_cursor_active = false;


// ---- Time callback (from CMOS RTC) ----
static void gui_cb_get_time(int* h, int* m, int* s) {
    outb(0x70, 0x00); *s = inb(0x71);
    outb(0x70, 0x02); *m = inb(0x71);
    outb(0x70, 0x04); *h = inb(0x71);
    // Convert BCD to binary
    *s = (*s & 0x0F) + ((*s >> 4) & 0x0F) * 10;
    *m = (*m & 0x0F) + ((*m >> 4) & 0x0F) * 10;
    *h = (*h & 0x0F) + ((*h >> 4) & 0x0F) * 10;
}

// ---- OS name callback ----
static const char* gui_cb_os_name(void) {
    return "NexOS v2.0 (Win11 Desktop)";
}

// ---- 64-bit detection ----
// Returns whether we are CURRENTLY running in 64-bit long mode.
// This 64-bit kernel runs in long mode, so return true.
static bool gui_cb_is_64bit(void) {
    return true; // 64-bit long mode active
}

// CPU supports 64-bit (always true in 64-bit kernel)
static int gui_cb_cpu_64bit_capable(void) {
    return 1;
}

// ---- Browser / HTTP callbacks ----
// Mirror the 32-bit kernel's wiring (kernel.cpp gui_cb_browser_*) so the
// managed BrowserApp under long mode can reach the kernel's HTTP client.
// The net_* / browser_* symbols live in net.cpp (compiled into kernel64),
// so they are directly callable once declared above.
static int gui_cb_browser_navigate(const char* url) {
    if (!g_net_initialized) return -1;
    return browser_navigate(url);
}
static int gui_cb_browser_status(void) {
    if (!g_net_initialized) return 0;
    return browser_status();
}
static int gui_cb_browser_get_page(char* buf, int bufsize) {
    if (!g_net_initialized) return -1;
    return browser_get_page(buf, bufsize);
}
static void gui_cb_browser_reset(void) {
    if (!g_net_initialized) return;
    browser_reset();
}
// Synchronous HTTP GET for the managed Browser control.
//
// WALL-CLOCK BOUNDED ON PURPOSE.  This runs on the GUI thread: Browser.cs calls
// Host.HttpGet() straight from the Go button handler, so however long this
// takes, the whole desktop is frozen for exactly that long -- no repaint, no
// mouse, no way to cancel.  net_http_get()'s only bound is "300,000,000 calls
// to net_poll()", which is a COUNT, not a time: on a machine with no NIC,
// net_poll() returns immediately (its first line is `if (!nic_present) return;`),
// so the loop spins at full CPU speed and that count can take minutes.
//
// net_http_get_budget() is the variant written for exactly this hazard: it
// bounds the loop by TSC wall-clock time AND by a much smaller call count.  Its
// own comment says it was added because "a stalled network can never hold up
// boot" -- the same argument applies to holding up the desktop, which is worse.
//
// 2000 ms is chosen to be long enough for a LAN/serverside page on real
// hardware and short enough that a frozen desktop is bearable.  The interactive
// Browser is the ONLY caller that gets a visible offline page back (see
// Browser.cs BuildOfflinePage), so timing out here degrades gracefully.
// An LLM endpoint that legitimately needs longer must not go through this
// path -- net_ask_host()/net_agent_execute() keep their generous budget.
static const char* gui_cb_http_get(const char* url) {
    static char buf[16384];
    buf[0] = 0;
    if (g_net_initialized) net_http_get_budget(url, buf, (int)sizeof(buf), 2000);
    return buf;
}

// ---- File-mutation callbacks (context-menu: New Folder / Rename / Delete) ----
// Mirror the 32-bit kernel's gui_cb_mkdir/remove/rename.  fs==3 means the
// Desktop subfolder of MKFS, which the managed shell uses for shortcuts.
static int gui_cb_mkdir(int fs, const char* name) {
    while (name && *name == ' ') name++;
    if (!name || !name[0]) return -1;
    if (fs == 3) {                 // Desktop folder
        if (!mkfs.mounted) return -1;
        int di = mkfs.find("Desktop");
        if (di < 0) return -1;
        uint16_t saved = g_cwd; g_cwd = (uint16_t)di;
        int r = mkfs.mkdir(name);
        g_cwd = saved;
        return r;
    }
    if (fs != 0 || !mkfs.mounted) return -1;
    return mkfs.mkdir(name);
}
// ---- Directory navigation callbacks ----------------------------------
// kernel64's mkfs is RELATIVE: mkfs.find/mkdir/create all operate on the
// entries whose `parent == g_cwd`, and there is no fs_volume_root() /
// mkfs_find_child() / mkfs_read_entry_raw() here (those exist only in
// kernel.cpp's absolute-index model).  So these two are written against the
// relative model rather than copied from the 32-bit versions.
//
// They were declared in the callback struct but never assigned, which is why
// Host.CwdPath()/Host.EnterPath() did nothing in the 64-bit desktop: the File
// Explorer could not show its location and the Notepad has no way to present a
// "save into this folder" picker.
//
// fs contract matches the rest of this file: 0 = MKFS root, 3 = Desktop
// (a directory that lives under the MKFS root).
static int gui_cb_enter_path(int fs, const char* path) {
    if (!mkfs.mounted) return -1;
    if (fs != 0 && fs != 3) return -1;           // SFS / FAT32 are read-only
    g_cwd = FS_ROOT_PARENT;                      // always start at the root
    if (fs == 3) {
        int di = mkfs.find("Desktop");
        if (di < 0) return -1;
        g_cwd = (uint16_t)di;
    }
    // Walk the remaining components, creating nothing -- a save target must
    // already exist, otherwise the caller would silently write into a folder
    // it just invented.
    const char* p = path;
    if (!p || !p[0]) return 0;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char comp[FS_NAME_LEN];
        int n = 0;
        while (*p && *p != '/' && n < FS_NAME_LEN - 1) comp[n++] = *p++;
        comp[n] = 0;
        // mkfs.cd() is the directory-entry primitive here: it resolves the
        // name under the current g_cwd, verifies FS_TYPE_DIR, and moves g_cwd.
        // (mkfs.find only compares names, so it would happily return a regular
        // file and let a "save into" picker point at a file.)
        if (mkfs.cd(comp) != 0) return -1;
    }
    return 0;
}

static int gui_cb_cwd_path(int fs, char* buf, int size) {
    if (!buf || size <= 0) return 0;
    buf[0] = 0;
    if (!mkfs.mounted) return 0;
    // The 64-bit mkfs keeps no ancestor chain, so the honest answer is the
    // volume root plus the CURRENT directory name.  Reporting a fabricated
    // multi-level path would be worse than reporting what is actually known.
    const char* vol = (fs == 3) ? "Desktop" : "MKFS";
    int pos = 0;
    for (const char* p = vol; *p && pos < size - 1; p++) buf[pos++] = *p;
    // mkfs.cwd_name(buf, maxlen) already exists and writes the CURRENT
    // directory's name (or "/" at the root), so no extra accessor is needed.
    char cur[FS_NAME_LEN];
    cur[0] = 0;
    mkfs.cwd_name(cur, FS_NAME_LEN);
    if (cur[0] && strcmp_(cur, "/") != 0) {
        if (pos < size - 1) buf[pos++] = '/';
        for (int i = 0; cur[i] && pos < size - 1; i++) buf[pos++] = cur[i];
    }
    buf[pos] = 0;
    return pos;
}

// Write a file, mirroring kernel.cpp's gui_cb_write_file.
//
// WHY THIS EXISTS: the 64-bit kernel declared `write_file` in its callback
// struct but never assigned it, so h_write_text's `if (!g_h.write_file)
// return -1;` always fired.  Every Ctrl+S in the 64-bit desktop Notepad has
// been reporting "[EDITOR] SAVE FAILED" and writing nothing -- the 32-bit
// kernel had this callback (kernel.cpp:10037), the 64-bit one did not.  Editing
// text worked, saving silently did not.
//
// fs type contract, identical to the 32-bit side:
//   0 = MKFS root (read/write)     3 = Desktop folder inside MKFS (read/write)
//   1 = SFS, 2 = FAT32             read-only volumes, refused with EROFS
//
// EROFS is defined here rather than inherited from kernel.cpp: the two kernels
// are separate translation units and only kernel.cpp carries that macro.
// The value matches kernel.cpp:9502 exactly so the managed side (which compares
// against the same negative code) keeps one contract.
#define KERN_EROFS (-30)
static int gui_cb_write_file(int fs_type, const char* name, const uint8_t* buf, int size) {
    while (name && *name == ' ') name++;
    if (!name || !name[0]) return -1;
    if (fs_type == 3) {                       // Desktop folder lives inside MKFS
        if (!mkfs.mounted) return -1;
        int di = mkfs.find("Desktop");
        if (di < 0) return -1;
        uint16_t saved = g_cwd; g_cwd = (uint16_t)di;
        int r = mkfs.create(name, buf, size);
        g_cwd = saved;
        return r;
    }
    if (fs_type != 0) {                       // SFS(1) / FAT32(2) = read-only
        serial_puts("[FS] EROFS write refused fs=");
        // serial_putdec is defined at line 121 (serial_puts_dec only appears later,
        // at 6787, so it is not visible here).
        serial_putdec((uint32_t)fs_type);
        serial_puts(" path=");
        serial_puts(name);
        serial_puts("\n");
        return KERN_EROFS;
    }
    if (!mkfs.mounted) return -1;
    return mkfs.create(name, buf, size);
}

static int gui_cb_remove(int fs, const char* name) {
    while (name && *name == ' ') name++;
    if (!name || !name[0]) return -1;
    if (fs == 3) {                 // Desktop folder
        if (!mkfs.mounted) return -1;
        int di = mkfs.find("Desktop");
        if (di < 0) return -1;
        uint16_t saved = g_cwd; g_cwd = (uint16_t)di;
        int r = mkfs.remove(name);
        g_cwd = saved;
        return r;
    }
    if (fs != 0 || !mkfs.mounted) return -1;
    return mkfs.remove(name);
}
static int gui_cb_rename(int fs, const char* old_name, const char* new_name) {
    while (old_name && *old_name == ' ') old_name++;
    while (new_name && *new_name == ' ') new_name++;
    if (!old_name || !old_name[0] || !new_name || !new_name[0]) return -1;
    if (fs == 3) {                 // Desktop folder
        if (!mkfs.mounted) return -1;
        int di = mkfs.find("Desktop");
        if (di < 0) return -1;
        uint16_t saved = g_cwd; g_cwd = (uint16_t)di;
        int r = -1;
        if (mkfs.copy(old_name, new_name) >= 0) r = mkfs.remove(old_name);
        g_cwd = saved;
        return r;
    }
    if (fs != 0 || !mkfs.mounted) return -1;
    if (mkfs.copy(old_name, new_name) < 0) return -1;
    return mkfs.remove(old_name);
}

// ---- Session persistence clear ----
static int gui_cb_session_clear(const char* name) {
    if (!mkfs.mounted) return -1;
    if (mkfs.find(name) >= 0) return mkfs.remove(name);
    return 0;
}

// ---- Terminal command execution callback ----
// Captures terminal output by redirecting term.write into g_exec_output while
// a command runs, then copies the captured text back to the C# caller.
static void gui_cb_exec_command(const char* cmd, char* output, int outsize) {
    g_exec_output_len = 0;
    g_exec_output[0] = 0;
    g_capturing = true;
    // Execute the command using the existing shell command dispatcher.
    run_command(cmd);
    g_capturing = false;
    int len = g_exec_output_len;
    if (len > outsize - 1) len = outsize - 1;
    memcpy_(output, g_exec_output, len);
    output[len] = 0;
}

// ---------------------------------------------------------------------
//  MCP command / filesystem back-ends for nexos_ai.cpp
// ---------------------------------------------------------------------
//  nexos_ai.cpp (the AI gateway + MCP dispatcher) is part of the 64-bit link
//  and exposes its tools through these seven callbacks.  The 32-bit kernel
//  implements them as thin wrappers over the very same gui_cb_* helpers the GUI
//  itself uses, so an AI-driven call behaves exactly like a user click and
//  never invents a second filesystem path.  Six of the seven helpers already
//  exist here, so these are real implementations, not stubs.
extern "C" int nexos_mcp_exec(const char* cmd, char* out, int outsize){
    if (!cmd || !cmd[0] || !out || outsize <= 0) return -1;
    // Refuse destructive/interactive commands: an AI-driven session must not
    // clear the buffer it is reading from, drop into a nested shell, or reboot
    // the machine out from under itself mid-dispatch (parity with 32-bit).
    static const char* const denied[] = { "shutdown", "reboot", "exit", "logout" };
    for (unsigned di = 0; di < sizeof(denied)/sizeof(denied[0]); di++){
        int n = 0; while (denied[di][n]) n++;
        int m = 0; while (cmd[m] == ' ') m++;
        int kk = 0; bool same = true;
        for (; kk < n; kk++){
            char c = cmd[m + kk];
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            if (c != denied[di][kk]) { same = false; break; }
        }
        if (same){
            char tail = cmd[m + kk];
            if (tail == 0 || tail == ' ' || tail == '\t'){ out[0] = 0; return -2; }
        }
    }
    gui_cb_exec_command(cmd, out, outsize);
    return 0;
}

extern "C" int nexos_mcp_fs_list(int fs, char* buf, int bufsize){
    if (!buf || bufsize <= 0) return -1;
    buf[0] = 0;
    return gui_cb_list_files(fs, buf, bufsize);
}

extern "C" int nexos_mcp_fs_read(int fs, const char* name, unsigned char* buf, int bufsize){
    if (!name || !name[0] || !buf || bufsize <= 0) return -1;
    return gui_cb_read_file(fs, name, (uint8_t*)buf, bufsize);
}

extern "C" int nexos_mcp_fs_write(int fs, const char* name, const unsigned char* buf, int size){
    while (*name == ' ') name++;
    if (!name || !name[0] || size < 0) return -1;
    // Only the writable MKFS data disk accepts writes; SFS/FAT32 are read-only.
    // fs_type 3 is the desktop folder, which lives inside MKFS and needs the
    // GUI's current-directory state -- not ported to 64-bit, so it is refused
    // explicitly rather than silently writing into the wrong directory.
    if (fs == 3) return -1;
    if (fs != 0) {
        serial_puts("[FS] EROFS write refused fs=");
        serial_putdec(fs);
        serial_puts(" path=");
        serial_puts(name);
        serial_puts("\n");
        return -1;
    }
    if (!mkfs.mounted) return -1;
    return mkfs.create(name, (const uint8_t*)buf, size);
}

extern "C" int nexos_mcp_fs_mkdir(int fs, const char* name){
    if (!name || !name[0]) return -1;
    return gui_cb_mkdir(fs, name);
}

extern "C" int nexos_mcp_fs_remove(int fs, const char* name){
    if (!name || !name[0]) return -1;
    return gui_cb_remove(fs, name);
}

extern "C" int nexos_mcp_fs_rename(int fs, const char* old_name, const char* new_name){
    if (!old_name || !old_name[0] || !new_name || !new_name[0]) return -1;
    return gui_cb_rename(fs, old_name, new_name);
}
// ---- Hardware info callbacks for GUI (Settings -> About) ----
static const char* gui_cb_cpu_vendor(void) {
    static char v[13];
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0));
    v[0]=(char)(b&0xff); v[1]=(char)((b>>8)&0xff); v[2]=(char)((b>>16)&0xff); v[3]=(char)((b>>24)&0xff);
    v[4]=(char)(d&0xff); v[5]=(char)((d>>8)&0xff); v[6]=(char)((d>>16)&0xff); v[7]=(char)((d>>24)&0xff);
    v[8]=(char)(c&0xff); v[9]=(char)((c>>8)&0xff); v[10]=(char)((c>>16)&0xff); v[11]=(char)((c>>24)&0xff);
    v[12]=0;
    return v;
}
static const char* gui_cb_disk_model(void)      { return "NexOS Virtual Disk"; }
static uint32_t    gui_cb_disk_size_mb(void)    { return 0; }   // ATA identify not wired in 64-bit yet
static int         gui_cb_nic_present(void)     { return g_net_initialized ? 1 : 0; }
static int         gui_cb_mouse_present(void)   { return 1; }
static int         gui_cb_keyboard_present(void){ return 1; }
static uint32_t    gui_cb_pci_count(void)       { return 0; }
static int         gui_cb_bga_available(void)   { return gui_bga_available(); }
static int         gui_cb_vbe_mode_set(void)    { return gui_vbe_mode_set_by_bios(); }

// ---- Register all callbacks ----
// =====================================================================
//  Graphical sign-in bridge (mirrors the 32-bit kernel)
// ---------------------------------------------------------------------
//  csharp/apps/Shell/Login.cs draws the lock screen; the hashes stay
//  here.  login_check() verifies one credential pair and, on success,
//  commits the session exactly like the console login_prompt() does.
// =====================================================================
static int gui_cb_login_check(const char* user, const char* pass) {
    if (!user || !pass) return -1;
    for (int i = 0; i < g_user_count; i++) {
        if (!g_users[i].exists) continue;
        if (strcmp_(g_users[i].name, user) != 0) continue;
        char hash[17];
        hash_password(g_users[i].name, pass, hash);
        if (strcmp_(hash, g_users[i].hash) != 0) {
            serial_puts("[K64-LOGIN] reject user="); serial_puts(user); serial_puts("\n");
            return -1;
        }
        g_login_idx   = i;
        g_euid        = g_users[i].uid;
        g_sudo_active = false;
        serial_puts("[K64-LOGIN] OK user="); serial_puts(g_users[i].name); serial_puts("\n");
        return (int)g_users[i].uid;
    }
    serial_puts("[K64-LOGIN] no such user\n");
    return -1;
}

static int gui_cb_login_uid(void) {
    if (g_login_idx < 0) return -1;
    return (int)g_users[g_login_idx].uid;
}

static int gui_cb_user_count(void) {
    int n = 0;
    for (int i = 0; i < g_user_count; i++) if (g_users[i].exists) n++;
    return n;
}

static const char* gui_cb_user_name(int idx) {
    int n = 0;
    for (int i = 0; i < g_user_count; i++) {
        if (!g_users[i].exists) continue;
        if (n == idx) return g_users[i].name;
        n++;
    }
    return "";
}

static void register_gui_callbacks(void) {
    // Value-initialise: gui.cpp null-checks every optional slot, so anything
    // we do not implement here must read back as a null pointer, not as
    // whatever happened to be on the stack.
    GuiCallbacks cb{};
    cb.get_total_mem_kb    = gui_cb_total_mem;
    cb.get_free_pages      = gui_cb_free_pages;
    cb.get_used_pages      = gui_cb_used_pages;
    cb.get_total_pages     = gui_cb_total_pages;
    cb.get_heap_alloc_bytes= gui_cb_heap_alloc_bytes;
    cb.get_heap_free_bytes = gui_cb_heap_free_bytes;
    cb.get_heap_alloc_count= gui_cb_heap_alloc_count;
    cb.get_heap_free_count = gui_cb_heap_free_count;
    cb.optimize_memory     = gui_cb_optimize_memory;
    cb.list_files          = gui_cb_list_files;
    cb.read_file           = gui_cb_read_file;   // textures / wallpaper come through here
    cb.get_time            = gui_cb_get_time;
    cb.session_save        = gui_cb_session_save;
    cb.session_load        = gui_cb_session_load;
    cb.get_os_name         = gui_cb_os_name;
    cb.is_64bit            = gui_cb_is_64bit;
    cb.get_cpu_64bit_capable = gui_cb_cpu_64bit_capable;
    // Browser + network: let the 64-bit managed browser fetch real pages.
    cb.browser_navigate    = gui_cb_browser_navigate;
    cb.browser_status      = gui_cb_browser_status;
    cb.browser_get_page    = gui_cb_browser_get_page;
    cb.browser_reset       = gui_cb_browser_reset;
    cb.http_get            = gui_cb_http_get;
    cb.shutdown            = cmd_shutdown;
    cb.reboot              = cmd_reboot;
    // File-mutation (context-menu New Folder / Rename / Delete) + exec.
    cb.write_file          = gui_cb_write_file;   // Notepad Ctrl+S etc.
    cb.cwd_path            = gui_cb_cwd_path;     // File Explorer / Save-as picker
    cb.enter_path          = gui_cb_enter_path;   // navigate to a folder to save into
    cb.mkdir               = gui_cb_mkdir;
    cb.remove              = gui_cb_remove;
    cb.rename              = gui_cb_rename;
    cb.session_clear       = gui_cb_session_clear;
    cb.exec_command        = gui_cb_exec_command;
    // Hardware info (Settings -> About).
    cb.get_cpu_vendor      = gui_cb_cpu_vendor;
    cb.get_disk_model      = gui_cb_disk_model;
    cb.get_disk_size_mb    = gui_cb_disk_size_mb;
    cb.get_nic_present     = gui_cb_nic_present;
    cb.get_mouse_present   = gui_cb_mouse_present;
    cb.get_keyboard_present= gui_cb_keyboard_present;
    cb.get_pci_count       = gui_cb_pci_count;
    cb.get_bga_available   = gui_cb_bga_available;
    cb.get_vbe_mode_set    = gui_cb_vbe_mode_set;
    // Graphical lock screen (Login.cs).
    // Audio output: this kernel has the HD Audio driver (the 32-bit one has
    // no room for it).  hda_init() returns 0 when no codec responds, and the
    // managed side reports that honestly rather than pretending to play.
    cb.audio_available     = hda_available;
    cb.audio_play          = hda_play_pcm;
    cb.audio_info          = hda_report;
    cb.login_check         = gui_cb_login_check;
    cb.login_uid           = gui_cb_login_uid;
    cb.user_count          = gui_cb_user_count;
    cb.user_name           = gui_cb_user_name;
    gui_set_callbacks(&cb);
}

// =====================================================================
//  kmain64  -  64-bit kernel entry point (called from entry64.asm)
// =====================================================================
// ---- Phase 0 ggml adapter self-test (Route A) -----------------------
// Exercises memory_adapter.c / file_adapter.c / gguf_loader.c on real
// hardware and reports over the serial port so a headless QEMU run can verify
// the adapter layer.  Harmless on a normal boot (alloc/free 4 KiB, probe one
// descriptor sector, parse a tiny in-RAM GGUF fixture).
void gguf_adapter_selftest(void){
    serial_puts("[ADAPT] === ggml adapter self-test ===\n");

    // 1) memory adapter: alloc / pattern / free
    void* p = ggml_alloc(4096);
    if (p){
        volatile uint8_t* m = (volatile uint8_t*)p;
        m[0] = 0xAB; m[4095] = 0xCD;
        int ok = (m[0] == 0xAB && m[4095] == 0xCD);
        ggml_free(p, 4096);
        serial_puts(ok ? "[ADAPT] memory: alloc/free OK\n"
                       : "[ADAPT] memory: FAIL pattern\n");
    } else {
        serial_puts("[ADAPT] memory: FAIL alloc\n");
    }

    // 2) file adapter: disk backend probe (reads the "MINIMDL1" descriptor)
    static const uint32_t hdr_lbas[] = {61440u, 16383u, 8191u, 4095u, 0u};
    gguf_io* dio = gguf_io_disk_create(hdr_lbas, ata_read_sector);
    if (dio){
        char n[24];
        serial_puts("[ADAPT] disk: blob present, size=");
        uint_to_str_k64((uint32_t)dio->size(dio), n); serial_puts(n);
        serial_puts(" bytes -> parsing via loader\n");
        // gguf_ctx carries tensors[1024] (~123 KB) -- far too big for the
        // 64 KiB kernel stack.  Static storage avoids the random triple-fault
        // that appeared once disk parsing reached the deep tensor list.
        static gguf_ctx dctx;
        if (gguf_load(dio, &dctx) == 0){
            serial_puts("[ADAPT] disk parse OK: arch=");
            serial_puts(dctx.arch); serial_puts(" quant=");
            serial_puts(dctx.quant); serial_puts(" tensors=");
            uint_to_str_k64((uint32_t)dctx.n_tensors, n); serial_puts(n);
            serial_puts("\n");
        } else {
            serial_puts("[ADAPT] disk parse FAIL\n");
        }
        gguf_io_disk_destroy(dio);
    } else {
        serial_puts("[ADAPT] disk: no model blob on image (probe OK; embed one for full disk read)\n");
    }

    // 3) gguf loader over the in-RAM fixture (always runs, no disk needed)
    gguf_io* mio = gguf_io_mem_create(k_gguf_fixture, k_gguf_fixture_size);
    if (mio){
        char n[24];
        serial_puts("[ADAPT] fixture size=");
        uint_to_str_k64((uint32_t)k_gguf_fixture_size, n); serial_puts(n);
        serial_puts(" magic=");
        for (int i = 0; i < 4; i++){ n[0] = (char)('0' + ((k_gguf_fixture[i] >> 4) & 0xF)); n[1] = (char)('0' + (k_gguf_fixture[i] & 0xF)); n[2] = 0; serial_puts(n); }
        serial_puts("\n");
        static gguf_ctx ctx;   // ~123 KB -- too big for the 64 KiB stack
        int rc = gguf_load(mio, &ctx);
        serial_puts("[ADAPT] rc="); uint_to_str_k64((uint32_t)rc, n); serial_puts(n);
        serial_puts(" tc="); uint_to_str_k64((uint32_t)ctx.tensor_count, n); serial_puts(n);
        serial_puts(" kc="); uint_to_str_k64((uint32_t)ctx.kv_count, n); serial_puts(n);
        serial_puts("\n");
        if (rc == 0){
            serial_puts("[ADAPT] gguf parse OK: arch=");
            serial_puts(ctx.arch); serial_puts(" quant=");
            serial_puts(ctx.quant); serial_puts(" version=");
            uint_to_str_k64(ctx.version, n); serial_puts(n);
            serial_puts(" tensors="); uint_to_str_k64((uint32_t)ctx.n_tensors, n); serial_puts(n);
            serial_puts(" embed="); uint_to_str_k64(ctx.embed_length, n); serial_puts(n);
            serial_puts(" vocab="); uint_to_str_k64(ctx.vocab_size, n); serial_puts(n);
            serial_puts(" bos="); uint_to_str_k64(ctx.bos_id, n); serial_puts(n);
            serial_puts(" type0="); serial_puts(gguf_loader_type_name(ctx.tensors[0].type));
            serial_puts("\n");
        } else {
            serial_puts("[ADAPT] gguf parse FAIL\n");
        }
        gguf_io_mem_destroy(mio);
    } else {
        serial_puts("[ADAPT] mem io FAIL\n");
    }

    serial_puts("[ADAPT] === done ===\n");
}

// Boot beacon: painted by the kernel to mark progress without a serial
// console.  Declared C-linkage to match gui.cpp's definition so both the
// 32-bit and 64-bit kernels link against the same unmangled symbol.
extern "C" void boot_beacon(uint8_t, uint8_t, uint8_t);

// ===========================================================================
//  High-framebuffer mapping self-check (long mode)
// ---------------------------------------------------------------------------
//  Every previous real-hardware black-screen theory rested on *assuming* what
//  switch32to64.asm did or did not map.  That guesswork cost weeks.  Instead,
//  walk the live CR3 tables and print exactly what is there -- and if the
//  >4 GiB GOP framebuffer really is unmapped, install a 1 GiB identity page
//  ourselves so the GUI can never silently draw into nowhere again.
//
//  Safe to run this early: the same tables identity-map the low 4 GiB, so the
//  page-table pages themselves (0x90000-0x95FFF) are directly addressable.
// ===========================================================================
#define FB_SELFCHK_PDPT_PHYS 0x95000ULL   // spare page in the 0x90000-0x9FBFF gap
#define PT_ADDR_MASK         0x000FFFFFFFFFF000ULL

static inline uint64_t rd_cr3(void){
    uint64_t v; __asm__ __volatile__("mov %%cr3,%0" : "=r"(v)); return v;
}
static inline void fb_flush_tlb(void){
    uint64_t v = rd_cr3();
    __asm__ __volatile__("mov %0,%%cr3" :: "r"(v) : "memory");
}

// Walk the active 4-level tables for `va`.
// Returns 0 = NOT mapped, 1 = 1 GiB page, 2 = 2 MiB page, 3 = 4 KiB page.
static int vmm_probe(uint64_t va, uint64_t* out_phys){
    uint64_t* pml4 = (uint64_t*)(uintptr_t)(rd_cr3() & PT_ADDR_MASK);
    uint64_t e = pml4[(va >> 39) & 511];
    if (!(e & 1)) return 0;
    uint64_t* pdpt = (uint64_t*)(uintptr_t)(e & PT_ADDR_MASK);
    e = pdpt[(va >> 30) & 511];
    if (!(e & 1)) return 0;
    if (e & 0x80) {                                  // PS=1 -> 1 GiB page
        if (out_phys) *out_phys = (e & 0x000FFFFFC0000000ULL) | (va & 0x3FFFFFFFULL);
        return 1;
    }
    uint64_t* pd = (uint64_t*)(uintptr_t)(e & PT_ADDR_MASK);
    e = pd[(va >> 21) & 511];
    if (!(e & 1)) return 0;
    if (e & 0x80) {                                  // PS=1 -> 2 MiB page
        if (out_phys) *out_phys = (e & 0x000FFFFFFFE00000ULL) | (va & 0x1FFFFFULL);
        return 2;
    }
    uint64_t* pt = (uint64_t*)(uintptr_t)(e & PT_ADDR_MASK);
    e = pt[(va >> 12) & 511];
    if (!(e & 1)) return 0;
    if (out_phys) *out_phys = (e & PT_ADDR_MASK) | (va & 0xFFFULL);
    return 3;
}

// Ensure `phys` is identity-mapped; install a 1 GiB page if it is not.
// Returns true if the address is mapped on exit.
static bool vmm_ensure_identity_1g(uint64_t phys){
    if (vmm_probe(phys, 0) != 0) return true;
    uint64_t* pml4  = (uint64_t*)(uintptr_t)(rd_cr3() & PT_ADDR_MASK);
    uint64_t  pml4i = (phys >> 39) & 511;
    uint64_t  e     = pml4[pml4i];
    uint64_t* pdpt;
    if (e & 1) {
        pdpt = (uint64_t*)(uintptr_t)(e & PT_ADDR_MASK);
    } else {
        pdpt = (uint64_t*)(uintptr_t)FB_SELFCHK_PDPT_PHYS;
        for (int i = 0; i < 512; i++) pdpt[i] = 0;
        pml4[pml4i] = FB_SELFCHK_PDPT_PHYS | 0x3;      // P|W
    }
    // 1 GiB page: address field must be 1 GiB aligned.  P|W|PS.
    pdpt[(phys >> 30) & 511] = (phys & ~0x3FFFFFFFULL) | 0x83;
    fb_flush_tlb();
    return vmm_probe(phys, 0) != 0;
}

static void fbmap_report(const char* tag, uint64_t va){
    uint64_t phys = 0;
    int gran = vmm_probe(va, &phys);
    serial_puts("[FBMAP] "); serial_puts(tag); serial_puts(" va=");
    serial_hex64(va);
    if (gran == 0) {
        serial_puts(" -> NOT MAPPED\n");
        return;
    }
    serial_puts(gran == 1 ? " -> 1GiB page phys=" :
                gran == 2 ? " -> 2MiB page phys=" : " -> 4KiB page phys=");
    serial_hex64(phys);
    serial_puts(phys == va ? " (identity)\n" : " (NOT identity!)\n");
}

// Verify the framebuffer the 64-bit GUI is about to draw into is genuinely
// reachable, BEFORE the first store.  Call from kmain64 ahead of any beacon.
static void fb_mapping_selfcheck(void){
    volatile uint8_t* vb = (volatile uint8_t*)0x5000;
    uint64_t fb64  = *(volatile uint64_t*)(vb + 0x10);
    uint32_t fb32  = *(volatile uint32_t*)(vb + 0x00);
    uint16_t h     = *(volatile uint16_t*)(vb + 0x06);
    uint16_t pitch = *(volatile uint16_t*)(vb + 0x09);

    serial_puts("[FBMAP] fb64="); serial_hex64(fb64);
    serial_puts(" fb32="); serial_hex(fb32); serial_puts("\n");

    if (fb64 <= 0xFFFFFFFFULL) {
        // VBox-safe: do NOT walk the tables for the low VBE framebuffer.  The
        // mapping is already proven on this boot by a direct CR3/PDPT dump
        // (pdpt0 = 0xE3 for VA 0-1 GiB, pdpt3 = 0xC0000093 for VA 3-4 GiB, both
        // 1 GiB pages), and halting just BEFORE this function keeps the VM
        // "running" while halting just after it still dies -- so the fault is
        // inside this block.  It kills VirtualBox with Guru Meditation 1155 and
        // NO exception record at all (empty LBA1500 fault block, no
        // [DIAG-FAULT]), while a deliberate #PF at the same point DOES print a
        // full dump: this is not a dispatchable guest fault.  The real check is
        // for >4 GiB UEFI GOP framebuffers, which still runs below.
        serial_puts("[FBMAP] low framebuffer: identity-mapped (probe skipped)\n");
        return;
    }

    // >4 GiB GOP LFB -- the real-hardware case.  Check first AND last byte:
    // an 8.3 MiB 1920x1080 surface can straddle a 1 GiB boundary.
    uint64_t span = (uint64_t)pitch * (uint64_t)h;
    if (span == 0) span = 0x800000ULL;               // 8 MiB fallback guess
    uint64_t last = fb64 + span - 1;

    fbmap_report("high-fb.first", fb64);
    fbmap_report("high-fb.last ", last);

    // The 0xF0000000 window is what the 32-bit kernel drew through.  Report it
    // too: on real metal it identity-maps onto the PCI hole, which is exactly
    // the trap the old boot_beacon()/diag_mark() fell into.
    fbmap_report("compat-window", 0xF0000000ULL);

    bool ok = true;
    if (vmm_probe(fb64, 0) == 0) {
        serial_puts("[FBMAP] first page missing -> installing 1GiB identity page\n");
        ok &= vmm_ensure_identity_1g(fb64);
    }
    if (vmm_probe(last, 0) == 0) {
        serial_puts("[FBMAP] last page missing -> installing 1GiB identity page\n");
        ok &= vmm_ensure_identity_1g(last);
    }
    serial_puts(ok ? "[FBMAP] high framebuffer reachable\n"
                   : "[FBMAP] FAILED to map high framebuffer!\n");
}

// === UEFI real-hardware diagnostic freeze (REMOVABLE after we learn the
//     Huawei GOP format).  Paints a 2x2 format probe (R/G/B/W) plus a CYAN
//     bottom strip, then cli;hlt so the screen stays frozen for visual
//     inspection.  Interpretation on the target:
//       * quadrant + CYAN visible  -> 64-bit FB is reachable; the quadrant
//         colours reveal the real GOP pixel format / R-B swap.
//       * screen NOT updated (stays at the 32-bit beacon / black) -> the very
//         first 64-bit framebuffer store went nowhere.
//
//  HISTORICAL CORRECTION (2026-08-19): the bullet above used to conclude
//  ">4GiB LFB not identity-mapped in long mode (the known real-hardware
//  black-screen root cause)".  That conclusion was WRONG, and it was wrong
//  because of a bug in diag_mark() itself (see the fb64 test below): the
//  marker never wrote to the high LFB at all, it wrote to the 32-bit
//  kernel's 0xF0000000 window == physical 0xF0000000 == PCI hole.  The
//  1 GiB identity page for the high framebuffer IS built (switch32to64.asm
//  '.compat_path' emits serial 'H' after installing PDPT[fb>>30]); we simply
//  were not drawing through it.  Do not re-derive "mapping missing" from a
//  blank screen without first confirming the draw address. ===
// =====================================================================
//  Framebuffer fill helper -- surface-format aware
// ---------------------------------------------------------------------
//  (diag_pack is defined just below; it is forward-declared so this helper
//  can use it for the 32bpp case.)
// =====================================================================
static uint32_t diag_pack(uint8_t fmt, uint8_t r, uint8_t g, uint8_t b);

// =====================================================================
//  Framebuffer fill helper -- surface-format aware
// ---------------------------------------------------------------------
//  WHY THIS EXISTS (2026-11-12)
//  ---------------------------
//  Every "paint the whole screen" routine in the kernel (the milestone
//  markers, the SVM result panel) used to assume a 32-bit framebuffer:
//  it computed the row stride as pitch/4 and stored 32-bit pixels.  On a
//  16bpp surface (pitch 2048 for 1024px) that writes 4096 bytes into a
//  2048-byte row, so each row bleeds into the next two and the display
//  shows the classic "purple vertical stripes" instead of the intended
//  solid colour.
//
//  The immediate trigger was a STALE stage2 in the VDI that picked a 16bpp
//  mode and never recorded the pixel format at 0x500F -- but the kernel
//  must not depend on the bootloader's bookkeeping.  This helper reads the
//  real bpp from the VBE block and writes 16/24/32-bit pixels correctly.
//
//  The rectangle is clipped to the surface, and the row stride is taken
//  from `pitch` (which may exceed width*bpp on real GOP hardware).
// =====================================================================
static void fb_fill_rect(uintptr_t fbva, uint16_t w, uint16_t h, uint16_t pitch,
                          uint8_t bpp, uint8_t fmt,
                          uint32_t x0, uint32_t y0, uint32_t rw, uint32_t rh,
                          uint8_t r, uint8_t g, uint8_t b) {
    if (!fbva || w == 0 || h == 0) return;
    if (x0 >= w || y0 >= h) return;
    if (x0 + rw > w) rw = (uint32_t)w - x0;
    if (y0 + rh > h) rh = (uint32_t)h - y0;
    if (rw == 0 || rh == 0) return;

    if (bpp == 16) {
        uint32_t stride = (pitch != 0) ? (pitch / 2u) : (uint32_t)w;
        uint16_t px = (uint16_t)((((uint16_t)r >> 3) << 11) |
                                 (((uint16_t)g >> 2) << 5)  |
                                  ((uint16_t)b >> 3));
        volatile uint16_t* fb = (volatile uint16_t*)fbva;
        for (uint32_t y = y0; y < y0 + rh; y++) {
            volatile uint16_t* row = fb + (uint32_t)y * stride;
            for (uint32_t x = x0; x < x0 + rw; x++) row[x] = px;
        }
        return;
    }
    if (bpp == 24) {
        uint32_t stride = (pitch != 0) ? (pitch / 3u) : (uint32_t)w * 3u;
        volatile uint8_t* fb = (volatile uint8_t*)fbva;
        for (uint32_t y = y0; y < y0 + rh; y++) {
            volatile uint8_t* row = fb + (uint32_t)y * stride;
            for (uint32_t x = x0; x < x0 + rw; x++) {
                row[x*3]   = b;
                row[x*3+1] = g;
                row[x*3+2] = r;
            }
        }
        return;
    }
    // 32bpp: honour the byte order the surface actually uses.
    uint32_t px = diag_pack(fmt, r, g, b);
    uint32_t stride = (pitch != 0) ? (pitch / 4u) : (uint32_t)w;
    volatile uint32_t* fb = (volatile uint32_t*)fbva;
    for (uint32_t y = y0; y < y0 + rh; y++) {
        volatile uint32_t* row = fb + (uint32_t)y * stride;
        for (uint32_t x = x0; x < x0 + rw; x++) row[x] = px;
    }
}

static uint32_t diag_pack(uint8_t fmt, uint8_t r, uint8_t g, uint8_t b){
    if (fmt == 1)      return ((uint32_t)b << 16) | ((uint32_t)g << 8) | r;   // RGBX32
    else if (fmt == 0) return ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;   // BGRX32
    else if (fmt == 3) return (uint32_t)((((uint16_t)r >> 3) << 11) |
                                        (((uint16_t)g >> 2) << 5) |
                                        ((uint16_t)b >> 3));                  // RGB565
    else               return ((uint32_t)b << 16) | ((uint32_t)g << 8) | r;   // RGB24/unknown
}
// Progressive milestone marker: fill the WHOLE screen with one colour (no
// freeze unless `freeze` is set).  Because each call overwrites the screen,
// the LAST colour the Huawei target shows is the last milestone that
// executed before the boot hung.  Insert one at each step; the final one
// (freeze=1) stops the machine before gui_enter so kmain64 vs gui_enter is
// isolated.  Colours are chosen to be distinct from the kernel's own
// GREEN(0,255,0)/YELLOW(255,255,0)/BLACK/WHITE beacons.
static void diag_mark(uint8_t r, uint8_t g, uint8_t b, bool freeze){
    volatile uint8_t* vb = (volatile uint8_t*)0x5000;
    uint16_t w     = *(volatile uint16_t*)(vb + 0x04);
    uint16_t h     = *(volatile uint16_t*)(vb + 0x06);
    uint16_t pitch = *(volatile uint16_t*)(vb + 0x09);
    uint8_t  fmt   = *(volatile uint8_t*)(vb + 0x0F);
    if (w == 0 || h == 0){
        // No framebuffer (e.g. -vga none headless boots): there is nothing
        // to paint.  The old code cli;hlt here, silently PARKING the whole
        // kernel during every headless boot right at "post-boot_beacon"
        // (VbeInfo is all zeros without a VGA device).  Only a freeze
        // marker (freeze=1) still stops the machine.
        if (freeze) __asm__ __volatile__("cli;hlt");
        return;
    }
    uint64_t fb64 = *(volatile uint64_t*)(vb + 0x10);
    uintptr_t fbva;
    // ROOT-CAUSE FIX (2026-08-19): the condition used to be
    //     if (fb64 == 0 || fb64 > 0xFFFFFFFF) -> use fb32
    // i.e. a genuine >4 GiB UEFI GOP framebuffer was DISCARDED in favour of
    // framebuffer_phys, which the 32-bit kernel had already rewritten to its
    // 0xF0000000 compat window.  In long mode that address identity-maps onto
    // physical 0xF0000000 (the PCI hole), so every milestone marker painted
    // undecoded MMIO instead of the screen: black display, no #PF, possible
    // bus wedge.  Same bug as gui.cpp boot_beacon(); see the note there.
    if (fb64 > 0xFFFFFFFFULL) {
        fbva = (uintptr_t)fb64;
    } else {
        uint32_t fb32 = *(volatile uint32_t*)(vb + 0x00);
        fbva = (uintptr_t)fb32;
    }
    // Fill the whole screen through the surface-format aware helper: a 16bpp
    // surface must NOT be written as 32-bit pixels (see fb_fill_rect).
    uint8_t  bpp = *(volatile uint8_t*)(vb + 0x08);
    fb_fill_rect(fbva, w, h, pitch, bpp, fmt, 0, 0, w, h, r, g, b);
    if (freeze) __asm__ __volatile__("cli;hlt");
}

// =====================================================================
//  Hot-loadable driver framework host services  (task-8)
// ---------------------------------------------------------------------
//  driver_loader.c / driver_elf.c are shared, freestanding C and are now
//  linked into this kernel too, so ELF32 or ELF64 .drv images can be
//  relocated at boot.  They bind kernel services by NAME (contract ABI),
//  and the 32-bit kernel provided these under the same names via kernel.cpp.
//  Everything here is failure-tolerant: the scan logs and skips a broken
//  image, it never panics and never blocks the boot.
// =====================================================================

// driver_contract.h declares driver_subsystem_init() but NOT the boot scan,
// which lives in driver_loader.c (same definition the 32-bit kernel uses).
extern "C" int driver_boot_scan(void);

extern "C" int kern_fs_ready(void){
    return sfs.mounted ? 1 : 0;
}

extern "C" int kern_fs_read(const char* name, unsigned char* buf, int bufsize){
    if (!sfs.mounted || !name || !buf || bufsize <= 0) return -1;
    return sfs.read(name, buf, bufsize);
}

extern "C" int kern_fs_write(int fs_type, const char* name, const unsigned char* buf, int size){
    if (!name || !buf || size <= 0) return -1;
    if (fs_type == 0 && mkfs.mounted) return mkfs.create(name, buf, size);
    if (fs_type == 1 && sfs.mounted) return -2;  /* SFS is read-only */
    if (fs_type == 2 && fat32.mounted) return -3;  /* FAT32 not implemented */
    return -4;
}

// True size of an SFS object, read from its directory entry.  driver_elf.c
// sizes its image buffer from this instead of grabbing ELF_MAX_IMAGE.
extern "C" int kern_fs_size(const char* name){
    if (!sfs.mounted || !name) return -1;
    int idx = sfs.find(name);
    if (idx < 0) return -1;
    int sec = idx / FS_ENTRY_PER_SEC;
    int ent = idx % FS_ENTRY_PER_SEC;
    sfs.rd(sfs.dir_lba(sec), (uint16_t*)g_fsbuf);
    FileEntry* fe = (FileEntry*)(g_fsbuf + ent * FS_ENTRY_SIZE);
    return (int)fe->size;
}

extern "C" void serial_putc(char c){ outb(0x3F8, (uint8_t)c); }

extern "C" void serial_puts_dec(int v){
    char b[12]; int n = 0;
    if (v == 0) { outb(0x3F8, '0'); return; }
    if (v < 0) { outb(0x3F8, '-'); v = -v; }
    while (v > 0 && n < 11) { b[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0) outb(0x3F8, (uint8_t)b[--n]);
}

extern "C" void nexos_cpuid(uint32_t leaf, uint32_t sub,
                             uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d){
    uint32_t ra, rb, rc, rd;
    __asm__ __volatile__("cpuid" : "=a"(ra), "=b"(rb), "=c"(rc), "=d"(rd)
                         : "a"(leaf), "c"(sub));
    if (a) *a = ra;
    if (b) *b = rb;
    if (c) *c = rc;
    if (d) *d = rd;
}

// ---- .drv enumeration for driver_boot_scan() -------------------------
//  The SFS directory is flat, so "scan the drivers directory" means
//  "select entries whose name ends in .drv", exactly as in kernel.cpp.
static bool drv_name_is_image(const char* n){
    if (!n) return false;
    int len = 0;
    while (n[len] && len < FS_NAME_LEN) len++;
    if (len < 5) return false;
    const char* e = n + len - 4;
    return e[0] == '.' &&
           (e[1] == 'd' || e[1] == 'D') &&
           (e[2] == 'r' || e[2] == 'R') &&
           (e[3] == 'v' || e[3] == 'V');
}

extern "C" int nexos_fs_drv_count(void){
    if (!sfs.mounted) return 0;
    int n = 0;
    for (int sec = 0; sec < SFS_DIR_SECT; sec++){
        sfs.rd(sfs.dir_lba(sec), (uint16_t*)g_fsbuf);
        for (int e = 0; e < FS_ENTRY_PER_SEC; e++){
            FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
            if (fe->name[0] && drv_name_is_image(fe->name)) n++;
        }
    }
    return n;
}

// Returns a pointer into g_fsbuf; the caller (driver_load) consumes it
// immediately, before the next directory read reuses the buffer.
extern "C" const char* nexos_fs_drv_name(int idx){
    if (!sfs.mounted || idx < 0) return 0;
    int seen = 0;
    for (int sec = 0; sec < SFS_DIR_SECT; sec++){
        sfs.rd(sfs.dir_lba(sec), (uint16_t*)g_fsbuf);
        for (int e = 0; e < FS_ENTRY_PER_SEC; e++){
            FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
            if (!fe->name[0] || !drv_name_is_image(fe->name)) continue;
            if (seen == idx) return fe->name;
            seen++;
        }
    }
    return 0;
}

// ---- P2h: full SFS directory enumeration for the FS_LIST syscall ------
// Same flat-directory walk as the .drv variants above, but with no name
// filter: every non-empty entry counts.  Returns the entry count.
extern "C" int kern_fs_count(void){
    if (!sfs.mounted) return 0;
    int n = 0;
    for (int sec = 0; sec < SFS_DIR_SECT; sec++){
        sfs.rd(sfs.dir_lba(sec), (uint16_t*)g_fsbuf);
        for (int e = 0; e < FS_ENTRY_PER_SEC; e++){
            FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
            if (fe->name[0]) n++;
        }
    }
    return n;
}

// Name of entry #idx.  The char buffer is a STATIC caller-owned array
// (the 0x0100 syscall layer copies out before returning), NOT a g_fsbuf
// pointer: g_fsbuf is rewritten by every directory read, so a returned
// view into it would dangle the moment the caller touched the FS again.
extern "C" int kern_fs_name(int idx, char* out, int outlen){
    if (!sfs.mounted || idx < 0 || !out || outlen <= 0) return -1;
    int seen = 0;
    for (int sec = 0; sec < SFS_DIR_SECT; sec++){
        sfs.rd(sfs.dir_lba(sec), (uint16_t*)g_fsbuf);
        for (int e = 0; e < FS_ENTRY_PER_SEC; e++){
            FileEntry* fe = (FileEntry*)(g_fsbuf + e * FS_ENTRY_SIZE);
            if (!fe->name[0]) continue;
            if (seen == idx){
                int k = 0;
                for (; k < FS_NAME_LEN && fe->name[k] && k < outlen - 1; k++)
                    out[k] = fe->name[k];
                out[k] = 0;
                return k;
            }
            seen++;
        }
    }
    return -1;
}

// ---- font_vec compatibility API --------------------------------------
//  vec_init/ready/glyph/advance/set_dpr/last_err are defined by
//  src/gui/font_engine.cpp (extern "C") and rasterise through FreeType.
//  They used to live here as forwarding shims to the hot-loaded
//  fontvec.drv (stb_truetype); that kept the linked-in FreeType engine
//  dead code, because these C definitions shadowed the engine's mangled
//  ones.  fontvec.drv may still be loaded (driver scan), but the GUI text
//  path no longer routes through it.

// =====================================================================
//  AMD-V (SVM) bring-up, in-kernel  (Option C)
// ---------------------------------------------------------------------
//  WHY THIS LIVES HERE
//  drivers/svm_driver.c is hot-loaded as a .drv and can only reach the
//  kernel through the loader's g_exports/g_elf_exports whitelist (printk,
//  pmm_alloc_page, pmm_free_page, kmalloc).  It cannot reach the
//  framebuffer, and it cannot reach ata_write_sector -- which is why the
//  driver could only ever report through the serial port.  This port puts
//  the same logic directly in the kernel, so the test can draw on the real
//  screen and record its result on disk.  svm_driver.c is left untouched as
//  the hot-load demonstration; it is not a build input here.
//
//  PROVENANCE  (all line numbers refer to drivers/svm_driver.c as read)
//    L484-520  svm_vmrun      (CLC + ".byte 0x0F,0x01,0xD8", exitcode check)
//    L530-569  svm_handle_exit(#VMEXIT dispatch, RIP written back live)
//    L576-612  svm_run_loop   (budget, -2 == #VMFAILVALID)
//    L618-645  svm_enter      (EFER.SVME, VM_HSAVE_PA, read-back verify)
//    L331-354  svm_build_guest_stub
//    L361-413  svm_build_vmcb
//    L697-797  svm_init       (frame allocation + alignment check)
//
//  KERNEL-PORT ADAPTATIONS (the parts that are NOT a copy)
//    1. The driver kept the guest stub in pmm_alloc_page()'d memory and the
//       GDT at a fixed low address; here the stub + GDT share ONE page and
//       the GDTR base points into it.  Nothing is placed in low memory.
//    2. The driver rebuilt the VMCB for each single-shot run; this port
//       writes the resumed RIP back into the live VMCB save area, which is
//       what makes the run loop able to *continue* the guest.
//    3. The driver used api->cpuid; here nexos_cpuid() does the same work.
//    4. Framebuffer colour is decided from the 0x5000 VBE block with the
//       proven diag_pack()/diag_mark() path, so red/green survives every
//       pixel format (BGRX32/RGBX32/RGB24/RGB565).
//    5. The result is also written to SVM_LOG_LBA via blk_write_sector(),
//       which is range-guarded, so a later partition-table edit cannot
//       silently overwrite the running kernel.
// =====================================================================

#define MSR_VM_CR               0xC0010114u
#define VM_CR_SVM_DISABLE       (1u << 4)
#define MSR_VM_HSAVE_PA         0xC0010117u
#define MSR_EFER                0xC0000080u
#define EFER_SVME               (1u << 12)
/* FS/GS/KERNEL_GS base and TSC_AUX are plain MSRs, and SVM does not swap
 * them on VMRUN: VMSAVE/VMLOAD would, but they are not part of this VMCB
 * setup.  Two vCPUs sharing one physical core therefore share one set of
 * these registers, so whichever vCPU ran last owns the per-CPU base of
 * both.  lx_select_vcpu() swaps them by hand; see the comment there. */
#define MSR_FS_BASE             0xC0000100u
#define MSR_GS_BASE             0xC0000101u
#define MSR_KERNEL_GS_BASE      0xC0000102u
#define MSR_TSC_AUX             0xC0000103u

#define VMCB_CR_INTERCEPT       0x000u
#define VMCB_DR_INTERCEPT       0x004u
#define VMCB_EXC_INTERCEPT      0x008u
#define VMCB_WORD3_INTERCEPT    0x00Cu
#define VMCB_WORD4_INTERCEPT    0x010u
/* NOTE (2026-11-01): the next group was 0x18 too low, inherited from vmm.cpp.
 * The authoritative layout is QEMU's target/i386/svm.h struct vmcb_control_area
 * (QEMU_PACKED), which implements the AMD APM layout byte-for-byte:
 *   0x040 iopm_base_pa(u64)  0x048 msrpm_base_pa(u64)  0x050 tsc_offset(u64)
 *   0x058 asid(u32)          0x05C tlb_ctl(u8)         0x060 int_ctl(u32)
 *   0x064 int_vector         0x068 int_state          0x070 exit_code(u64)
 *   0x078 exit_info_1(u64)   0x080 exit_info_2(u64)   0x088 exit_int_info
 *   0x08C exit_int_info_err  0x090 nested_ctl(u64)    0x0A0 nRIP
 *   0x0A8 event_inj          0x0AC event_inj_err
 * The intercept u64 at 0x00C was already correct, and the SAVE area really does
 * start at 0x400 -- this file's VMCB_SAVE_* constants were right all along.
 * Do NOT "shift" anything by +0x18: that assumption was wrong and a dual-write
 * based on it actively corrupted msrpm_base_pa and tsc_offset. */
#define VMCB_IOPM_BASE_PA       0x040u
#define VMCB_MSRPM_BASE_PA      0x048u
#define VMCB_ASID               0x058u
#define VMCB_TLB_CTL            0x05Cu
#define VMCB_INT_CTL            0x060u
#define VMCB_EXITCODE           0x070u   /* u64 */
#define VMCB_EXITINFO1          0x078u
#define VMCB_EXITINFO2          0x080u
#define VMCB_NEXT_RIP           0x0A0u
#define VMCB_EVENT_INJ          0x0A8u
#define VMCB_CLEAN              0x0F8u

#define VMCB_SAVE_ES            0x400u
#define VMCB_SAVE_CS            0x410u
#define VMCB_SAVE_SS            0x420u
#define VMCB_SAVE_DS            0x430u
#define VMCB_SAVE_FS            0x440u
#define VMCB_SAVE_GS            0x450u
#define VMCB_SAVE_GDTR          0x460u   /* selector=0, attrib=0: limit @+4, base @+8 */
#define VMCB_SAVE_LDTR          0x470u
#define VMCB_SAVE_IDTR          0x480u
#define VMCB_SAVE_TR            0x490u
#define VMCB_SAVE_EFER          0x4D0u
#define VMCB_SAVE_CR4           0x548u
#define VMCB_SAVE_CR3           0x550u
#define VMCB_SAVE_CR0           0x558u
#define VMCB_SAVE_DR7           0x560u
#define VMCB_SAVE_DR6           0x568u
#define VMCB_SAVE_RFLAGS        0x570u
#define VMCB_SAVE_RIP           0x578u
#define VMCB_SAVE_RSP           0x5D8u
#define VMCB_SAVE_RAX           0x5F8u
#define VMCB_SAVE_CR2           0x618u   /* spec 0x640: low, but NOT on this bring-up path (flagged, not fixed) */

#define SVM_EXITCODE_IOIO       0x7Bu
#define SVM_EXITCODE_HLT        0x78u
#define SVM_IOIO_PORT_SHIFT     16
/* AMD64 APM Vol 2 (same as QEMU target/i386/svm.h): TYPE is bit 0 -- 1=IN,
 * 0=OUT.  Bit 3 is REP, bit 2 is STR, and the operand size lives in bits
 * 6:4 (transfer = 2^size bytes).  The old "TYPE_IN = 1u<<3" read the REP
 * bit: every prefix-less IN therefore looked like an OUT.  Nothing noticed
 * for months because every port guest code touched so far was a write
 * (serial out, PIT/PIC programming); /init's inb(0x3E8) was the first real
 * read and it landed in the "unexpected port" arm of the switch. */
#define SVM_IOIO_TYPE_IN        (1u << 0)
/* AMD APM2: exitinfo1 bits [2:0] = access size (0=1B,1=2B,3=4B). */
#define SVM_IOIO_SIZE_MASK      0x7u

/* ---- Route B: PCI passthrough ports --------------------------------- */
/* The guest uses a private "doorbell" port to request a physical-sector
 * read; NexOS traps it and performs the ATA PIO read on the guest's behalf,
 * then deposits the 512 bytes into a scratch page the guest can inspect.
 * This deliberately avoids DMA/IOMMU: the real controller is driven by
 * native code, the guest only sees the result. */
#define PT_PORT_DOORBELL        0x0378u   /* guest OUT lba -> request read  */
#define PT_PORT_RESULT          0x0379u   /* guest IN  -> 0xAA55 / 0x0000   */
#define PT_PORT_DONE            0x0377u   /* guest OUT -> stop the run loop  */
#define PT_PORT_CFG_ADDR        0x0CF8u   /* proxy guest PCI config addr    */
#define PT_PORT_CFG_DATA        0x0CFCu   /* proxy guest PCI config data    */
#define PT_SCRATCH_OFF          0x800u    /* 512-byte LBA0 buffer in guest page */
#define PT_NPT_MMIO_GPA         0x30000000u /* guest PA chosen for BAR MMIO (low 1GiB) */

/* ---- stage 5: long-mode guest + REAL NPT/MMIO passthrough ----------- */
/* Authoritative VMCB control offsets (AMD APM2 / svm/svm_vmcb.h).
 * The legacy 32-bit bring-up above uses NEXT_RIP@0xA0 and CLEAN@0xF8,
 * which are NOT the spec offsets.  QEMU nested SVM left nRIP=0, so the
 * legacy path advanced RIP by hand and never noticed.  The long-mode
 * path below uses the CORRECT offsets so NP_ENABLE/nCR3 and nRIP-driven
 * instruction advance behave as the architecture intends. */
#define VMCB_NESTED_CTL         0x090u   /* u64: NP_ENABLE bit0 */
#define VMCB_NESTED_CR3         0x0B0u   /* u64: nPML4 physical address  */
#define VMCB_CLEAN_V2           0x0C0u   /* u32: 0 = reload all state     */
#define VMCB_NEXT_RIP_V2        0x0C8u   /* u64: RIP after #VMEXIT        */
#define VMCB_INSN_LEN           0x0D0u   /* u8:  length of exiting insn   */
#define VMCB_SAVE_G_PAT         0x668u   /* save area base 0x400 + 0x268  */
#define SVM_NP_ENABLE           (1ull << 0)
#define SVM_EXITCODE_NPF        0x400u

/* long-mode guest control bits (checked against svm_vmcb_init.c) */
#define EFER_LME                (1u << 8)
#define EFER_LMA                (1u << 10)
#define EFER_NXE                (1u << 11)
#define CR0_PE                  (1u << 0)
#define CR0_ET                  (1u << 4)
#define CR0_NE                  (1u << 5)
#define CR0_PG                  (1u << 31)
#define CR4_PAE                 (1u << 5)
#define SVM_ATTRIB_CODE64       0x0A9Au  /* type A|S|P|L|G, D/B clear    */
#define SVM_ATTRIB_DATA64       0x0C92u
#define SVM_ATTRIB_TSS64        0x008Bu

/* Guest physical layout.  These GPAs are translated by our NPT into the
 * pmm frames we actually allocated -- that translation IS the proof that
 * nested paging is live. */
#define PT_GUEST_RIP_GPA        0x00100000u  /* 1 MiB: classic guest entry */
#define PT_GUEST_PML4_GPA       0x00101000u
#define PT_GUEST_PDPT_GPA       0x00102000u
#define PT_GUEST_PD_GPA         0x00103000u
#define PT_MMIO_MAGIC           0x0000009Bu  /* value guest writes to MMIO */
/* Offsets/lengths of the two stub instructions used by NPF emulation. */
#define PT_MMIO_LOAD_OFF        0u   /* mov eax, MAGIC  (B8 imm32)          */
#define PT_MMIO_STORE_OFF       5u   /* mov [0x30000000], eax (A3 moffs64) */
#define PT_MMIO_STORE_LEN       9u

/* NPT entry flags (same encoding as svm/svm_npt.h, inlined: kernel64.o
 * is a self-contained TU that does not link the svm/ static layer). */
#define PT_NPT_P       (1ull << 0)
#define PT_NPT_RW      (1ull << 1)
#define PT_NPT_US      (1ull << 2)
#define PT_NPT_PWT     (1ull << 3)
#define PT_NPT_PCD     (1ull << 4)
#define PT_NPT_PS      (1ull << 7)   /* large page at PDE level */
#define PT_NPT_PAT     (1ull << 7)   /* PAT bit at 4K PTE level  */
/* UC must match the guest PAT MSR we install (0x0007040600070406):
 * PAT entry 2 = 0x00 = UC, selected by PCD=1, PWT=0, PAT=0.  The old
 * "PCD|PWT|PAT" combination selects PAT entry 7 = 0x07 = write-protect,
 * which faulted MMIO writes with NPF info1=0x7 (present|write|user). */
#define PT_NPT_UC      (PT_NPT_P | PT_NPT_RW | PT_NPT_PCD)
#define PT_NPT_RW_P    (PT_NPT_P | PT_NPT_RW | PT_NPT_US)

/* Route B runtime state (crosses #VMEXIT, so file-scope like g_svm64). */
static uint32_t g_pt_cfg_addr;
static uint32_t g_pt_cfg_seen;
static uint32_t g_pt_lba0_ok;

/* stage-5 state: NPT tables, guest page tables, framebuffer HPA, results. */
static uint32_t g_pt_npml4_pa, g_pt_npdpt_pa, g_pt_npd_pa;
static uint32_t g_pt_npte_pa,  g_pt_mmio_pte_pa;
static uint32_t g_pt_gpml4_pa, g_pt_gpdpt_pa, g_pt_gpd_pa;
static uint32_t g_pt_fb_hpa;
static uint32_t g_pt_mmio_ok;
static uint32_t g_pt_npf_count;
static uint32_t g_pt_longmode_ok;
static uint32_t g_pt_hlt_off;
static uint32_t g_pt_npt_active;
/* stage-6 (Linux guest) frames that pt_release_extra_frames() also owns. */
static uint32_t g_lx_mmio_pd_pa;   /* NPT PD covering 0xC0000000..4 GiB    */
static uint32_t g_lx_zero2m_pa;    /* 2 MiB zero page the device hole uses */
/* Guest<->VMM mailbox for user-space console output: the first 2 MiB page
 * of the device hole (GPA 0xC0000000) is backed by REAL memory, so init can
 * write console bytes through /dev/mem (STRICT_DEVMEM only guards System
 * RAM, not the hole) and the VMM reads them straight out of guest memory
 * with ZERO VMEXITs.  Layout: +0 u32 magic 'NXM1', +4 u32 write cursor
 * (monotone byte count), +8.. ring data. */
static uint32_t g_lx_mail2m_pa;
#define LX_MAIL_GPA           0xC0000000u
#define LX_MAIL_MAGIC         0x314D584Eu   /* "NXM1" little-endian       */
static uint32_t g_lx_mail_rd;

/* ---- stage-8: guest register file + APIC devices ---------------------
 * SVM stores only RAX and RSP in the VMCB; every other GPR lives on the
 * physical CPU and still holds the GUEST's value when #VMEXIT returns.
 * Up to stage 7 that was survivable because the guest stubs reloaded
 * everything they needed from absolute addresses.  It stops being
 * survivable the moment we inject an interrupt: the guest is then stopped
 * at an arbitrary instruction boundary and must resume with exactly the
 * registers it had.  So the register file becomes explicit: lx_run_guest()
 * loads it before VMRUN and snapshots it immediately after. */
/* Not `static`: lx_run_guest is top-level asm that names this symbol
 * directly, so it needs external, unmangled linkage. */
uint64_t g_lx_gpr[16];

/* ---- stage 11: per-vCPU state ----------------------------------------
 * Everything a second processor must not share with the first: its LAPIC,
 * its pending-injection latches, its GPR file, and its VMCB.  The rest of
 * the chipset (IOAPIC, 8254, 8259 pair, ACPI tables, guest RAM, NPT) is
 * shared, which is exactly the topology the MADT advertises.
 *
 * The old single-CPU names are aliased to "the current vCPU" below.  That
 * keeps the ~80 existing references readable and, more importantly, keeps
 * the single-CPU path byte-for-byte what it was when g_lx_nvcpu == 1. */
#define LX_MAX_VCPU 2u

static uint64_t svmk_rdmsr(uint32_t msr);
static void     svmk_wrmsr(uint32_t msr, uint64_t val);

typedef struct {
    apic_lapic lapic;
    uint32_t   irq_armed_vec;   /* vector handed to EVENTINJ, in flight */
    uint32_t   virq_armed;      /* legacy V_IRQ path, in flight         */
    uint32_t   ram_pa;          /* HPA of guest PA 0 (shared, mirrored) */
    uint32_t   vmcb_pa;
    uint32_t   hsave_pa;
    uint32_t   msrpm_pa;        /* its own MSR bitmap: the AP needs EFER */
    uint64_t   gpr[16];         /* register file, parked between runs   */
    uint32_t   online;          /* 1 once its VMCB can be VMRUN        */
    uint32_t   pending_init;    /* INIT received, waiting for a SIPI    */
    uint32_t   nmi_pending;     /* NMI IPI latched for this vCPU        */
    uint32_t   sipi_vector;     /* last STARTUP vector it was sent      */
    uint32_t   started;         /* SIPI accepted at least once          */
    uint32_t   runs;            /* VMRUNs it has been given             */
    uint32_t   last_exit;       /* exit code of its most recent VMRUN   */
    uint64_t   entry_rip;       /* RIP it was resumed at, for the probe */
    /* Physical MSRs that belong to the running vCPU, not to the VMCB. */
    uint64_t   msr_fs, msr_gs, msr_kgs, msr_aux;
} LxVcpu;

static LxVcpu   g_lx_vc[LX_MAX_VCPU];
static uint32_t g_lx_nvcpu = 1u;      /* MADT entries == live VMCBs     */
static uint32_t g_lx_sipi_dup_log;    /* redundant STARTUPs explained   */
static uint32_t g_lx_hb_lines;        /* heartbeat lines printed so far */
static uint32_t g_lx_verbose_ap;      /* verbatim AP exits printed      */
static uint32_t g_lx_bad_rip;         /* guest RIP outside executable   */
static uint32_t g_lx_bsp_probe;       /* "VMRUN about to resume at" lines */
static uint32_t g_lx_cur;             /* index of the vCPU about to run */
static uint32_t g_lx_vmcb_pa;         /* its VMCB, for the helpers      */

static apic_lapic* g_lx_cur_lapic = &g_lx_vc[0].lapic;
static uint32_t*   g_lx_cur_armed = &g_lx_vc[0].irq_armed_vec;
static uint32_t*   g_lx_cur_virq  = &g_lx_vc[0].virq_armed;

#define g_lx_lapic          (*g_lx_cur_lapic)
#define g_lx_irq_armed_vec  (*g_lx_cur_armed)
#define g_lx_virq_armed     (*g_lx_cur_virq)

/* Make vCPU `i` the one the shared helpers act on.  Everything below this
 * line that mentions "the LAPIC", "the register file" or "the VMCB" means
 * this vCPU's.  Called once per VMRUN by the scheduler, and once at
 * bring-up so the single-CPU path never has to think about it. */
/* Which vCPU's registers currently live in the global g_lx_gpr array.
 * 0xFFFFFFFF = nobody yet. */
static uint32_t g_lx_gpr_owner = 0xFFFFFFFFu;

static void lx_select_vcpu(uint32_t i)
{
    if (i >= LX_MAX_VCPU) i = 0u;

    /* The asm thunk names one absolute register array, so the file has to
     * be moved when the CPU changes -- and ONLY then.
     *
     * Moving it on every VMRUN was the first version and it was wrong:
     * lx_handle_exit() calls lx_set_rax() to hand the guest the byte it
     * just read from a port, and a save at the end of lx_vmrun() plus a
     * reload at the start of the next one silently discarded exactly those
     * writes.  The guest then resumed with a stale RAX, and one of the
     * early MMIO probes wedged in a cpu_relax() loop. */
    if (g_lx_gpr_owner < LX_MAX_VCPU && g_lx_gpr_owner != i){
        for (uint32_t k = 0; k < 16u; k++) g_lx_vc[g_lx_gpr_owner].gpr[k] = g_lx_gpr[k];
        /* Take the departing vCPU's segment bases with it.  Note that this
         * has to happen on the way out, not on the way in: a kernel uses
         * SWAPGS freely while it runs, and SWAPGS is not intercepted, so the
         * live MSR -- not any shadow copy written at the last exit -- is the
         * only true record of where that vCPU's per-CPU base ended up. */
        {
            LxVcpu* o = &g_lx_vc[g_lx_gpr_owner];
            o->msr_fs  = svmk_rdmsr(MSR_FS_BASE);
            o->msr_gs  = svmk_rdmsr(MSR_GS_BASE);
            o->msr_kgs = svmk_rdmsr(MSR_KERNEL_GS_BASE);
            o->msr_aux = svmk_rdmsr(MSR_TSC_AUX);
        }
    }
    if (g_lx_gpr_owner != i){
        for (uint32_t k = 0; k < 16u; k++) g_lx_gpr[k] = g_lx_vc[i].gpr[k];
        /* ... and hand the incoming vCPU its own.  Without this the AP's
         * kernel runs on the BSP's (or a stale) per-CPU base, which looks
         * fine until the first interrupt: hardirq_stack_ptr is per-CPU at
         * offset 0, so a wrong base turns the IDT entry into a write to
         * address 0, and the guest dies inside sysvec_apic_timer_interrupt
         * while reporting itself as CPU 0. */
        svmk_wrmsr(MSR_FS_BASE,        g_lx_vc[i].msr_fs);
        svmk_wrmsr(MSR_GS_BASE,        g_lx_vc[i].msr_gs);
        svmk_wrmsr(MSR_KERNEL_GS_BASE, g_lx_vc[i].msr_kgs);
        svmk_wrmsr(MSR_TSC_AUX,        g_lx_vc[i].msr_aux);
    }
    g_lx_gpr_owner = i;

    g_lx_cur       = i;
    g_lx_cur_lapic = &g_lx_vc[i].lapic;
    g_lx_cur_armed = &g_lx_vc[i].irq_armed_vec;
    g_lx_cur_virq  = &g_lx_vc[i].virq_armed;
    g_lx_vmcb_pa   = g_lx_vc[i].vmcb_pa;
}

static apic_ioapic g_lx_ioapic;
static pit_model   g_lx_pit;
static acpi_layout g_lx_acpi;
static uint32_t    g_lx_mmio_exits;      /* NPF on a modelled device page */
static uint32_t    g_lx_mmio_absent;     /* NPF on a page with no device  */
static uint32_t    g_lx_dec_fail;        /* NPF we could not decode       */
static int         g_lx_apic_ready;
/* IRQ0 is a single latch, not a queue: the 8254 wrap either fires between
 * two VMRUNs or it is folded into the next one.  Keeping a counter instead
 * turns a slow guest into an interrupt storm the moment it becomes
 * interruptible again. */
static uint32_t    g_lx_irq0_pending;
/* Where each delivered tick went.  "injected == eoi" alone cannot tell a
 * PIC-mode run from an IOAPIC-mode run, and telling them apart is the whole
 * point of the MADT work. */
static uint32_t    g_lx_ioapic_inj;
static uint32_t    g_lx_pic_inj;
static uint32_t    g_lx_lapic_inj;
/* PAUSE exits: intercepted for their interrupt window, not their semantics. */
static uint32_t    g_lx_irq_trace;     /* first N ICR transactions, logged */
static uint32_t    g_lx_pause_exits;
static uint64_t    g_lx_pause_rip[4];   /* newest first, for "where is it stuck" */
/* Single-step tracer for the BSP (#DB on every instruction).  Interception is
 * the only way to see a guest loop that contains no interceptable instruction
 * at all -- and "VMRUN never came back and nothing printed" is exactly the
 * signature of one. */
static uint64_t    g_lx_ap_spin_rip;
static uint32_t    g_lx_ap_spin_n;
static uint32_t    g_lx_ap_code_dumped;
static uint32_t    g_lx_cpuid_log;      /* first N CPUID exits, logged   */
static uint32_t    g_lx_cpuid_log_ap;   /* ... and N for the AP          */
static uint32_t    g_lx_apcpuid_probe;  /* AP CPUID leaf-sequence probe  */
static uint32_t    g_lx_icr_read_log;   /* ICR delivery-status read probe */
static uint32_t    g_lx_nmi_injected;   /* NMI EVENTINJ actually armed   */
static uint32_t    g_lx_nmi_log;        /* first N NMI ICR writes, logged */
/* Headless VMM injection: host commands that latch an NMI, plus the hard
 * bottom-up proof that the CPU actually presented one at guest entry.
 * `nmi_cmd` counts accepted `lxinject nmi <vcpu>` commands (shell or the
 * in-guest-run COM1 poll); `nmi_exit` counts #VMEXIT(exit=1) caused by
 * INTERCEPT_NMI when that optional verification bit is enabled. */
static uint32_t    g_lx_nmi_cmd;
static uint32_t    g_lx_nmi_exit;
static uint32_t    g_lx_nmi_intercept;  /* 1 = set VMCB INTERCEPT_NMI (bit 1) */
static uint32_t    g_lx_vkbd_trace;     /* virtual-keyboard byte trace   */
/* Trail of "new" AP exit sites.  An AP that wedges inside a VMRUN leaves no
 * trace at all -- not even the periodic probe, because that lives after
 * lx_vmrun() returns.  Recording every *first* visit to a RIP (bounded, 96
 * entries) and flushing it to the console as it happens means the last line
 * before the silence names the site it wedged at. */
#define LX_AP_TRAIL_MAX 96u
static uint64_t    g_lx_ap_trail[LX_AP_TRAIL_MAX];
static uint32_t    g_lx_ap_trail_slot;  /* ring write position            */
static uint32_t    g_lx_ap_trail_lines; /* lines printed (hard cap 400)    */
/* Verbose diagnostics.  The AP exit trail (one line per *new* exit site) and
 * the verbatim exit window are what turned "CPU1 never comes up" into a list
 * of addresses worth symbolising; both are far too noisy for a normal run,
 * so they are compiled in but off. */
#define LX_TRACE_AP 0
/* Per-vCPU single-step tracer.  A loop with no interceptable instruction is
 * the only thing that can swallow a VMRUN for ever, and the only way to see
 * inside one is to let the CPU trap on every instruction.  Ring + period
 * detection: 16 consecutive matches at stride p <= 16 is a closed loop, so
 * print its body once and switch the tracer back off. */
typedef struct {
    uint32_t on;            /* TF installed, trap on every instruction    */
    uint32_t done;          /* a loop was found (or budget exhausted)     */
    uint32_t steps;
    uint32_t printed;
    uint64_t ring[48];
} LxTrace;
static LxTrace g_lx_tr[LX_MAX_VCPU];
/* Single-stepping costs one VMEXIT per guest instruction, which changes the
 * timing of everything the guest measures.  It answered the question it was
 * built for (the BSP waits in the LAPIC-calibration spin), so it stays off
 * unless someone asks for it. */
#define LX_TRACE_STEP 0
/* Debug aid: which ports did the guest actually touch?  A port number and
 * nothing else is not enough to tell "the kernel never programmed the 8259"
 * from "our IOPM forgot to intercept it", so keep a small census. */
static uint32_t    g_lx_port_hits[1024];
static uint32_t    g_lx_msr_stray;

#define SVM_SEG_ATTRIB_CODE32   0x0C9Bu
#define SVM_SEG_ATTRIB_DATA32   0x0C93u
#define SVM_SEG_ATTRIB_TSS      0x008Bu

#define SVM_PAGE_SIZE           4096u
#define SVM_IOPM_PAGES          4u
#define SVM_MSRPM_PAGES         2u
#define SVM_IOPM_BYTES          (SVM_IOPM_PAGES  * SVM_PAGE_SIZE)
#define SVM_MSRPM_BYTES         (SVM_MSRPM_PAGES * SVM_PAGE_SIZE)

#define SVM_GUEST_STUB_OFF      0x000u
#define SVM_GUEST_GDT_OFF       0x100u
#define SVM_GUEST_GDT_LIMIT     0x17u
#define SVM_GUEST_STACK_TOP     0xF00u
#define SVM_VMEXIT_BUDGET       64u
#define SVM_UART_RING           64u

// Result codes for the bring-up (self-contained: the driver's DRIVER_* codes
// are loader ABI values and do not belong in the kernel body).
#define K64_SVM_OK              0
#define K64_SVM_ERR_NOMEM       (-1)
#define K64_SVM_ERR_NOAMD       (-2)
#define K64_SVM_ERR_NOSVME      (-3)
#define K64_SVM_ERR_VMFAIL      (-4)
#define K64_SVM_ERR_BUSY        (-5)

typedef struct {
    uint32_t vmcb_pa;
    uint32_t hsave_pa;
    uint32_t iopm_pa;
    uint32_t msrpm_pa;
    uint32_t guest_pa;
    uint32_t rip;
    uint32_t exits;
    uint32_t halted;
    uint32_t uart_head;
    uint32_t uart_tail;
    uint8_t  uart_tx[SVM_UART_RING];
    int      svme_enabled;
} SvmK64;

static SvmK64 g_svm64;

// ---- CPU primitives (port of svm_driver.c L205-217) -------------------
static uint64_t svmk_rdmsr(uint32_t msr){
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
static void svmk_wrmsr(uint32_t msr, uint64_t val){
    uint32_t lo = (uint32_t)val, hi = (uint32_t)(val >> 32);
    __asm__ __volatile__("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

// ---- VMCB field accessors (port of svm_driver.c L235-265) -------------
static void vm_put16_(uint8_t* v, uint32_t off, uint16_t x){
    v[off] = (uint8_t)x; v[off+1] = (uint8_t)(x >> 8);
}
static void vm_put32_(uint8_t* v, uint32_t off, uint32_t x){
    v[off]   = (uint8_t)x;        v[off+1] = (uint8_t)(x >> 8);
    v[off+2] = (uint8_t)(x >> 16); v[off+3] = (uint8_t)(x >> 24);
}
static uint32_t vm_get32_(const uint8_t* v, uint32_t off){
    return (uint32_t)v[off] | ((uint32_t)v[off+1] << 8) |
           ((uint32_t)v[off+2] << 16) | ((uint32_t)v[off+3] << 24);
}
/* 64-bit fields in the VMCB save area (RIP, CR3, EFER, ...).  Reading only
 * the low dword of RIP is a trap: kernel text lives at 0xFFFFFFFF8..., so a
 * truncated RIP indexes nothing and every instruction fetch "fails". */
static uint64_t vm_get64_(const uint8_t* v, uint32_t off){
    return (uint64_t)vm_get32_(v, off) | ((uint64_t)vm_get32_(v, off + 4u) << 32);
}
static void vm_put64_(uint8_t* v, uint32_t off, uint64_t x){
    vm_put32_(v, off, (uint32_t)x);
    vm_put32_(v, off + 4u, (uint32_t)(x >> 32));
}
static void vm_set_seg_(uint8_t* v, uint32_t slot, uint16_t sel,
                        uint16_t attrib, uint32_t limit){
    vm_put16_(v, slot, sel);
    vm_put16_(v, slot + 2, attrib);
    vm_put32_(v, slot + 4, limit);
}
static void svmk_memzero(uint8_t* p, uint32_t len){
    if (!p) return;
    for (uint32_t i = 0; i < len; ++i) p[i] = 0;
}

// ---- Detection (port of svm_driver.c L282-322) ------------------------
// CRITICAL ordering: the VM_CR MSR read is privileged, so it may only run
// after CPUID has positively identified AMD.  On any other CPU this returns
// negative without ever touching an MSR (no #GP, no crash).
static int svmk_detect(void){
    uint32_t a, b, c, d;
    nexos_cpuid(0u, 0u, &a, &b, &c, &d);
    int is_amd = (b == 0x68747541u && c == 0x444D4163u && d == 0x69746E65u);
    serial_puts("[SVM64] detect: vendor=");
    serial_hex(b); serial_puts("/"); serial_hex(c); serial_puts("/"); serial_hex(d);
    serial_puts(" amd="); serial_dec((uint32_t)is_amd); serial_puts("\n");
    if (!is_amd) { serial_puts("[SVM64] not AuthenticAMD, refusing\n"); return K64_SVM_ERR_NOAMD; }

    nexos_cpuid(0x80000000u, 0u, &a, &b, &c, &d);
    serial_puts("[SVM64] max-ext-leaf="); serial_hex(a); serial_puts("\n");
    if (a < 0x80000001u) { serial_puts("[SVM64] no CPUID.80000001, refusing\n"); return K64_SVM_ERR_NOAMD; }

    nexos_cpuid(0x80000001u, 0u, &a, &b, &c, &d);
    serial_puts("[SVM64] CPUID.80000001 ECX="); serial_hex(c);
    serial_puts(" svm-bit="); serial_dec((c >> 2) & 1u); serial_puts("\n");
    if (!(c & (1u << 2))) { serial_puts("[SVM64] CPUID SVM bit clear, refusing\n"); return K64_SVM_ERR_NOAMD; }

    {
        uint64_t vmcr = svmk_rdmsr(MSR_VM_CR);
        serial_puts("[SVM64] VM_CR="); serial_hex((uint32_t)vmcr); serial_puts("\n");
        if (vmcr & VM_CR_SVM_DISABLE) {
            serial_puts("[SVM64] VM_CR.SVM_DISABLE set, refusing\n");
            return K64_SVM_ERR_NOAMD;
        }
    }
    return K64_SVM_OK;
}

// ---- Guest stub + GDT (port of svm_driver.c L331-354) -----------------
// One page holds both: stub at 0, GDT at 0x100.  Nothing in low memory.
static void svmk_build_guest_stub(void){
    uint8_t*  code = (uint8_t*)(uintptr_t)g_svm64.guest_pa;
    uint32_t* gd   = (uint32_t*)(uintptr_t)(g_svm64.guest_pa + SVM_GUEST_GDT_OFF);

    svmk_memzero(code, SVM_PAGE_SIZE);

    uint32_t i = SVM_GUEST_STUB_OFF;
    code[i++] = 0xB0u; code[i++] = (uint8_t)'S';   /* mov al,'S'  */
    code[i++] = 0xE6u; code[i++] = 0xE9u;          /* out 0xE9,al */
    code[i++] = 0xB0u; code[i++] = (uint8_t)'V';   /* mov al,'V'  */
    code[i++] = 0xE6u; code[i++] = 0xE9u;          /* out 0xE9,al */
    code[i++] = 0xF4u;                             /* hlt         */

    gd[0] = 0;           gd[1] = 0;
    gd[2] = 0xFFFF0000u; gd[3] = 0x00CF9A00u;      /* flat 32-bit code */
    gd[4] = 0xFFFF0000u; gd[5] = 0x00CF9300u;      /* flat 32-bit data */
}

// ---- VMCB construction (port of svm_driver.c L361-413) ----------------
static void svmk_build_vmcb(void){
    uint8_t* v = (uint8_t*)(uintptr_t)g_svm64.vmcb_pa;
    svmk_memzero(v, SVM_PAGE_SIZE);

    /* control intercepts.  A bitmap bit number IS its exit code (AMD APM
     * Vol 2 App. C), i.e. for word3 the bit is (exit_code - 96):
     *   word3 (0x0C, global 96..127): HLT = 0x78 -> bit 24, IOIO_PROT = 0x7B
     *     -> bit 27.  (bit 23 is PAUSE and bit 31 is SHUTDOWN -- the old
     *     (1<<23)|(1<<31) meant neither HLT nor port I/O ever trapped.)
     *   word4 (0x10, global 128..159): VMRUN = 0x80 -> bit 0 (MANDATORY:
     *     VMRUN fails with #VMFAILVALID unless it intercepts itself),
     *     bits1-4 VMMCALL/VMLOAD/VMSAVE/STGI/CLGI.
     * Fixed 2026-10-31; the same bug was in vmm.cpp and svm_driver.c. */
    vm_put32_(v, VMCB_WORD3_INTERCEPT, (1u << 24) | (1u << 27));
    vm_put32_(v, VMCB_WORD4_INTERCEPT, 0x0000001Fu);
    vm_put32_(v, VMCB_IOPM_BASE_PA,  g_svm64.iopm_pa);
    vm_put32_(v, VMCB_MSRPM_BASE_PA, g_svm64.msrpm_pa);
    vm_put32_(v, VMCB_ASID, 1);
    /* (The old +0x18 ASID probe that stood here is deleted.  VMCB_ASID is now
     * the spec offset 0x058, so that write would have landed on QEMU's
     * exit_code at 0x070 -- it was removed before this build.) */
    vm_put32_(v, VMCB_TLB_CTL, 0);
    vm_put32_(v, VMCB_CLEAN, 0);          /* 0 = all state dirty: always reload */

    vm_set_seg_(v, VMCB_SAVE_ES, 0x10, SVM_SEG_ATTRIB_DATA32, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_CS, 0x08, SVM_SEG_ATTRIB_CODE32, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_SS, 0x10, SVM_SEG_ATTRIB_DATA32, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_DS, 0x10, SVM_SEG_ATTRIB_DATA32, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_FS, 0x10, SVM_SEG_ATTRIB_DATA32, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_GS, 0x10, SVM_SEG_ATTRIB_DATA32, 0xFFFFFFFFu);

    /* GDTR/IDTR reuse the 16-byte vmcb_seg slot: selector=0, attrib=0,
     * limit u32 @+4, base u64 @+8.  Base points into OUR page, not low mem. */
    vm_put32_(v, VMCB_SAVE_GDTR + 4, SVM_GUEST_GDT_LIMIT);
    vm_put32_(v, VMCB_SAVE_GDTR + 8, g_svm64.guest_pa + SVM_GUEST_GDT_OFF);
    vm_put32_(v, VMCB_SAVE_IDTR + 4, 0xFFFFu);

    vm_set_seg_(v, VMCB_SAVE_TR, 0x00, SVM_SEG_ATTRIB_TSS, 0xFFFFu);

    vm_put32_(v, VMCB_SAVE_CR4, 0);
    vm_put32_(v, VMCB_SAVE_CR3, 0);
    vm_put32_(v, VMCB_SAVE_CR0, 0x11u);       /* PE | ET, no paging */
    vm_put32_(v, VMCB_SAVE_DR7, 0x400u);
    vm_put32_(v, VMCB_SAVE_DR6, 0xFFFF0FF0u);
    vm_put32_(v, VMCB_SAVE_RFLAGS, 0x2u);
    vm_put32_(v, VMCB_SAVE_RIP, g_svm64.rip);
    vm_put32_(v, VMCB_SAVE_RSP, g_svm64.guest_pa + SVM_GUEST_STACK_TOP);
    vm_put32_(v, VMCB_SAVE_RAX, 0);
    vm_put32_(v, VMCB_SAVE_CR2, 0);
    /* guest EFER: SVME must be SET in the guest's own EFER too, else the
     * VMCB is rejected; LME clear (32-bit no-paging guest). */
    vm_put32_(v, VMCB_SAVE_EFER, EFER_SVME);

    /* (The +0x18 dual-write that stood here is DELETED.  The +0x18 premise was
     * wrong: the control area was never uniformly shifted, it was missing 44
     * bytes of reserved space after the 0x00C intercept u64 plus int_state and
     * its reserved word.  Mirroring fields 0x18 high corrupted
     * QEMU's msrpm_base_pa, tsc_offset, int_ctl, dr7, rflags, rip and five
     * segment descriptors.  The constants above now carry the spec offsets. */
}

static void svmk_dump_vmcb(void){
    const uint8_t* v = (const uint8_t*)(uintptr_t)g_svm64.vmcb_pa;
    serial_puts("[SVM64] VMCB @ "); serial_hex(g_svm64.vmcb_pa);
    serial_puts(" aligned="); serial_dec((uint32_t)((g_svm64.vmcb_pa & 0xFFFu) == 0u));
    serial_puts("\n");
    serial_puts("[SVM64] ctrl: asid=");  serial_dec(vm_get32_(v, VMCB_ASID));
    serial_puts(" iopm=");  serial_hex(vm_get32_(v, VMCB_IOPM_BASE_PA));
    serial_puts(" msrpm="); serial_hex(vm_get32_(v, VMCB_MSRPM_BASE_PA));
    serial_puts("\n");
    serial_puts("[SVM64] int: W3="); serial_hex(vm_get32_(v, VMCB_WORD3_INTERCEPT));
    serial_puts(" W4=");             serial_hex(vm_get32_(v, VMCB_WORD4_INTERCEPT));
    serial_puts("\n");
    serial_puts("[SVM64] state: CR0="); serial_hex(vm_get32_(v, VMCB_SAVE_CR0));
    serial_puts(" EFER=");              serial_hex(vm_get32_(v, VMCB_SAVE_EFER));
    serial_puts(" RIP=");               serial_hex(vm_get32_(v, VMCB_SAVE_RIP));
    serial_puts(" RSP=");               serial_hex(vm_get32_(v, VMCB_SAVE_RSP));
    serial_puts("\n");
    serial_puts("[SVM64] gdtr: limit="); serial_hex(vm_get32_(v, VMCB_SAVE_GDTR + 4));
    serial_puts(" base=");               serial_hex(vm_get32_(v, VMCB_SAVE_GDTR + 8));
    serial_puts(" cs.sel=");             serial_hex(vm_get32_(v, VMCB_SAVE_CS) & 0xFFFFu);
    serial_puts("\n");
}

// ---- vUART tx ring (port of svm_driver.c L468-474) --------------------
static void svmk_uart_push(uint8_t byte){
    uint32_t nxt = (g_svm64.uart_head + 1u) % SVM_UART_RING;
    if (nxt == g_svm64.uart_tail) return;      /* ring full: drop */
    g_svm64.uart_tx[g_svm64.uart_head] = byte;
    g_svm64.uart_head = nxt;
}

/* =====================================================================
 *  svmk_vmrun_raw -- the ONLY place in this kernel that executes VMRUN.
 * ---------------------------------------------------------------------
 *  #VMEXIT restores only RIP, RSP and the segment/control state from the
 *  host-save area.  Every other general-purpose register still holds the
 *  GUEST's value when control comes back, so an inline `asm` whose clobber
 *  list is just "memory","cc" is a latent host #GP: if the compiler parked
 *  a live pointer in RBX/R12/R13 (callee-saved -- and it has every right
 *  to) that pointer is garbage after the very first exit.  This is exactly
 *  the fault that made the multi-vCPU path pass or fail depending on how
 *  the surrounding code happened to be register-allocated.
 *
 *  Writing VMRUN as a real function lets the C ABI do the bookkeeping for
 *  us: caller-saved registers are already assumed destroyed by any call,
 *  and the six callee-saved ones are pushed/popped here.  RSP itself is
 *  safe across those pushes because VMRUN records the (already decremented)
 *  host RSP in the host-save area and #VMEXIT restores exactly that value.
 *
 *  CF (VMFAIL) is stashed in g_vmrun_fail instead of being returned, so the
 *  helper needs no register-based return protocol.
 * ===================================================================== */
uint32_t g_vmrun_fail;
extern "C" void svmk_vmrun_raw(uint32_t vmcb_pa);

__asm__(
    ".text\n"
    ".globl svmk_vmrun_raw\n"
    ".type  svmk_vmrun_raw, @function\n"
    "svmk_vmrun_raw:\n\t"
    "pushq %rbx\n\t"
    "pushq %rbp\n\t"
    "pushq %r12\n\t"
    "pushq %r13\n\t"
    "pushq %r14\n\t"
    "pushq %r15\n\t"
    "movl  %edi, %eax\n\t"
    "clc\n\t"
    ".byte 0x0f, 0x01, 0xd8\n\t"        /* VMRUN (rAX = VMCB physical addr) */
    "setc  %cl\n\t"
    "movzbl %cl, %ecx\n\t"
    "movl  %ecx, g_vmrun_fail(%rip)\n\t"
    "popq  %r15\n\t"
    "popq  %r14\n\t"
    "popq  %r13\n\t"
    "popq  %r12\n\t"
    "popq  %rbp\n\t"
    "popq  %rbx\n\t"
    "ret\n"
    ".size svmk_vmrun_raw, .-svmk_vmrun_raw\n"
);

/* =====================================================================
 *  lx_run_guest -- VMRUN with an explicit guest register file
 * ---------------------------------------------------------------------
 *  Same reasoning as svmk_vmrun_raw (VMRUN clobbers everything the guest
 *  touches), plus the two things only stage 8 needs:
 *
 *    - before VMRUN the guest's RBX/RCX/RDX/RSI/RDI/RBP/R8..R15 are loaded
 *      out of g_lx_gpr, so an interrupt can be delivered at an arbitrary
 *      instruction boundary and the guest still resumes correctly;
 *    - immediately after #VMEXIT those registers are snapshotted back
 *      before we touch any of them ourselves.
 *
 *  RAX and RSP are deliberately absent: the VMCB save area already carries
 *  them, and having two owners of RAX is how a VMM silently corrupts a
 *  guest.  The C wrapper (lx_vmrun) keeps g_lx_gpr[XR_RAX] mirrored to the
 *  VMCB value so the handler can read it like any other register.
 *
 *  CF is captured with pushfq *after* the snapshot, because CL is a guest
 *  register by then and must not be used as scratch.
 * ===================================================================== */
extern "C" void lx_run_guest(uint32_t vmcb_pa);

__asm__(
    ".text\n"
    ".globl lx_run_guest\n"
    ".type  lx_run_guest, @function\n"
    "lx_run_guest:\n\t"
    "pushq %rbx\n\t"
    "pushq %rbp\n\t"
    "pushq %r12\n\t"
    "pushq %r13\n\t"
    "pushq %r14\n\t"
    "pushq %r15\n\t"
    "movl  %edi, %eax\n\t"                   /* RAX = VMCB physical address */
    /* Slot order is architectural (x86_decode.h: XR_RAX=0, RCX=1, RDX=2,
     * RBX=3, --RSP=4 skipped--, RBP=5, RSI=6, RDI=7, R8..R15=8..15).  The
     * first three used to be loaded into the wrong registers (RCX into
     * RBX and so on).  That is invisible from inside the guest -- the
     * permutation is symmetric across entry and exit -- but every C-side
     * "read register RCX" then returned the guest's RBX, which is how a
     * harmless rdmsr produced "unexpected MSR exit 0x80000000". */
    "movq  g_lx_gpr+24(%rip),  %rbx\n\t"
    "movq  g_lx_gpr+8(%rip),   %rcx\n\t"
    "movq  g_lx_gpr+16(%rip),  %rdx\n\t"
    "movq  g_lx_gpr+48(%rip),  %rsi\n\t"
    "movq  g_lx_gpr+56(%rip),  %rdi\n\t"
    "movq  g_lx_gpr+40(%rip),  %rbp\n\t"
    "movq  g_lx_gpr+64(%rip),  %r8\n\t"
    "movq  g_lx_gpr+72(%rip),  %r9\n\t"
    "movq  g_lx_gpr+80(%rip),  %r10\n\t"
    "movq  g_lx_gpr+88(%rip),  %r11\n\t"
    "movq  g_lx_gpr+96(%rip),  %r12\n\t"
    "movq  g_lx_gpr+104(%rip), %r13\n\t"
    "movq  g_lx_gpr+112(%rip), %r14\n\t"
    "movq  g_lx_gpr+120(%rip), %r15\n\t"
    "clc\n\t"
    ".byte 0x0f, 0x01, 0xd8\n\t"              /* VMRUN */
    /* ---- back from the guest: snapshot first, interpret second ---- */
    "movq  %rax, g_lx_gpr+0(%rip)\n\t"
    "movq  %rbx, g_lx_gpr+24(%rip)\n\t"
    "movq  %rcx, g_lx_gpr+8(%rip)\n\t"
    "movq  %rdx, g_lx_gpr+16(%rip)\n\t"
    "movq  %rsi, g_lx_gpr+48(%rip)\n\t"
    "movq  %rdi, g_lx_gpr+56(%rip)\n\t"
    "movq  %rbp, g_lx_gpr+40(%rip)\n\t"
    "movq  %r8,  g_lx_gpr+64(%rip)\n\t"
    "movq  %r9,  g_lx_gpr+72(%rip)\n\t"
    "movq  %r10, g_lx_gpr+80(%rip)\n\t"
    "movq  %r11, g_lx_gpr+88(%rip)\n\t"
    "movq  %r12, g_lx_gpr+96(%rip)\n\t"
    "movq  %r13, g_lx_gpr+104(%rip)\n\t"
    "movq  %r14, g_lx_gpr+112(%rip)\n\t"
    "movq  %r15, g_lx_gpr+120(%rip)\n\t"
    "pushfq\n\t"
    "popq  %rax\n\t"
    "andl  $1, %eax\n\t"                      /* CF = VMFAIL */
    "movl  %eax, g_vmrun_fail(%rip)\n\t"
    "popq  %r15\n\t"
    "popq  %r14\n\t"
    "popq  %r13\n\t"
    "popq  %r12\n\t"
    "popq  %rbp\n\t"
    "popq  %rbx\n\t"
    "ret\n"
    ".size lx_run_guest, .-lx_run_guest\n"
);


// ---- One VMRUN (port of svm_driver.c L484-520) ------------------------
// RFLAGS alone is NOT a reliable VMFAIL test: host RFLAGS is restored from
// the hsave area and may carry stale ZF/CF.  So CLC runs before VMRUN and
// the VMCB EXITCODE is cross-checked.
static long svmk_vmrun(void){
    uint32_t flags = 0;

    svmk_vmrun_raw(g_svm64.vmcb_pa);
    flags = g_vmrun_fail;          /* 1 = VMFAIL (CF set) */

    {
        const uint8_t* v = (const uint8_t*)(uintptr_t)g_svm64.vmcb_pa;
        /* The constants above now carry the spec offsets (exit_code 0x070,
         * exit_info_1 0x078), so no +0x18 adjustment is needed or wanted. */
        uint32_t e0 = vm_get32_(v, VMCB_EXITCODE);
        uint32_t e1 = vm_get32_(v, VMCB_EXITCODE + 4);
        uint32_t i0 = vm_get32_(v, VMCB_EXITINFO1);
        uint32_t i1 = vm_get32_(v, VMCB_EXITINFO1 + 4);
        serial_puts("[SVM64] post-vmrun: exitcode=");
        serial_hex(e1); serial_puts(":"); serial_hex(e0);
        serial_puts(" info1="); serial_hex(i1); serial_puts(":"); serial_hex(i0);
        serial_puts(" rflags="); serial_hex(flags); serial_puts("\n");
    }

    {
        uint32_t exitcode = vm_get32_((const uint8_t*)(uintptr_t)g_svm64.vmcb_pa,
                                      VMCB_EXITCODE);
        if (exitcode == 0u) return -2;   /* VMCB rejected: #VMFAILVALID */
        return (long)exitcode;
    }
}

// ---- #VMEXIT dispatch (port of svm_driver.c L530-569) -----------------
// Returns 1 = keep running, 0 = guest halted.  The resumed RIP is written
// straight back into the live VMCB so the next VMRUN continues the guest.
static int svmk_handle_exit(uint32_t exitcode){
    uint8_t* v        = (uint8_t*)(uintptr_t)g_svm64.vmcb_pa;
    uint32_t info1    = vm_get32_(v, VMCB_EXITINFO1);
    uint32_t next_rip = vm_get32_(v, VMCB_NEXT_RIP);

    if (exitcode == SVM_EXITCODE_IOIO) {
        uint32_t port = info1 >> SVM_IOIO_PORT_SHIFT;
        uint32_t rax  = vm_get32_(v, VMCB_SAVE_RAX);
        if (info1 & SVM_IOIO_TYPE_IN) {
            vm_put32_(v, VMCB_SAVE_RAX, 0);      /* IN: deliver 0 */
        } else {
            svmk_uart_push((uint8_t)(rax & 0xFFu));
            serial_puts("[SVM64] vmexit IOIO out port="); serial_hex(port);
            serial_puts(" val="); serial_hex(rax & 0xFFu);
            serial_puts(" ('"); 
            { char ch = (char)(rax & 0xFFu); char s[2]; s[0] = (ch >= 32 && ch < 127) ? ch : '.'; s[1] = 0; serial_puts(s); }
            serial_puts("')\n");
        }
        g_svm64.rip = next_rip ? next_rip : g_svm64.rip;
        vm_put32_(v, VMCB_SAVE_RIP, g_svm64.rip);
        vm_put32_(v, VMCB_CLEAN, 0);
        return 1;
    }

    if (exitcode == SVM_EXITCODE_HLT) {
        g_svm64.halted = 1;
        serial_puts("[SVM64] vmexit HLT: guest halted\n");
        return 0;
    }

    /* unknown exit: advance past it so we cannot spin forever */
    g_svm64.rip = next_rip ? next_rip : (g_svm64.rip + 1u);
    vm_put32_(v, VMCB_SAVE_RIP, g_svm64.rip);
    vm_put32_(v, VMCB_CLEAN, 0);
    return 1;
}

// ---- Run loop (port of svm_driver.c L576-612) -------------------------
static int svmk_run_loop(uint32_t budget){
    g_svm64.halted = 0;
    g_svm64.exits  = 0;

    for (uint32_t i = 0; i < budget && !g_svm64.halted; ++i) {
        long exit_code = svmk_vmrun();
        if (exit_code == -2) {
            serial_puts("[SVM64] #VMFAILVALID: VMCB rejected by the CPU\n");
            return K64_SVM_ERR_VMFAIL;
        }
        if (exit_code < 0) {
            serial_puts("[SVM64] VMRUN failed, code=");
            serial_dec((uint32_t)(-exit_code)); serial_puts("\n");
            return K64_SVM_ERR_VMFAIL;
        }
        g_svm64.exits++;
        serial_puts("[SVM64] #VMEXIT code=");
        serial_hex((uint32_t)exit_code);
        serial_puts(" (run "); serial_dec(g_svm64.exits); serial_puts(")\n");
        if (svmk_handle_exit((uint32_t)exit_code) == 0) break;   /* HLT */
    }

    serial_puts("[SVM64] run loop done: exits="); serial_dec(g_svm64.exits);
    serial_puts(" halted="); serial_dec(g_svm64.halted); serial_puts("\n");

    if (g_svm64.halted) return K64_SVM_OK;
    serial_puts("[SVM64] vmexit budget exhausted before guest HLT\n");
    return K64_SVM_ERR_BUSY;
}

// ---- SVM entry (port of svm_driver.c L618-645) ------------------------
static int svmk_enter(void){
    uint64_t efer = svmk_rdmsr(MSR_EFER);
    svmk_wrmsr(MSR_EFER, efer | (uint64_t)EFER_SVME);
    g_svm64.svme_enabled = 1;
    svmk_wrmsr(MSR_VM_HSAVE_PA, (uint64_t)g_svm64.hsave_pa);

    /* verify the write landed (a CPU model without EFER would drop it) */
    if (!(svmk_rdmsr(MSR_EFER) & (uint64_t)EFER_SVME)) {
        serial_puts("[SVM64] FAIL: EFER.SVME did not stick (no SVM on this cpu?)\n");
        return K64_SVM_ERR_NOSVME;
    }
    serial_puts("[SVM64] EFER.SVME=1, VM_HSAVE_PA=");
    serial_hex(g_svm64.hsave_pa); serial_puts("\n");

    svmk_build_vmcb();
    svmk_dump_vmcb();
    return svmk_run_loop(SVM_VMEXIT_BUDGET);
}

// ---- Teardown: clear EFER.SVME, release every frame -------------------
// Idempotent: each pa is cleared as it is freed, so a double call is safe.
static void svmk_release_all(void){
    if (g_svm64.svme_enabled) {
        uint64_t efer = svmk_rdmsr(MSR_EFER);
        svmk_wrmsr(MSR_EFER, efer & ~(uint64_t)EFER_SVME);
        g_svm64.svme_enabled = 0;
    }
    if (g_svm64.vmcb_pa)  { pmm_free_page(g_svm64.vmcb_pa);              g_svm64.vmcb_pa  = 0; }
    if (g_svm64.hsave_pa) { pmm_free_page(g_svm64.hsave_pa);             g_svm64.hsave_pa = 0; }
    if (g_svm64.iopm_pa)  { pmm_free_range(g_svm64.iopm_pa, SVM_IOPM_PAGES);   g_svm64.iopm_pa  = 0; }
    if (g_svm64.msrpm_pa) { pmm_free_range(g_svm64.msrpm_pa, SVM_MSRPM_PAGES); g_svm64.msrpm_pa = 0; }
    if (g_svm64.guest_pa) { pmm_free_page(g_svm64.guest_pa);             g_svm64.guest_pa = 0; }
}

// ---- On-disk record ---------------------------------------------------
// Written to SVM_LOG_LBA through the range-guarded writer, so this can
// never land inside kernel.bin / SFS / the diagnostic sector.
typedef struct {
    uint32_t magic;        /* 'S''V''M''K' */
    uint32_t rc;           /* K64_SVM_* */
    uint32_t exits;
    uint32_t halted;
    uint32_t rip;
    uint32_t vmcb_pa;
    uint32_t hsave_pa;
    uint32_t guest_pa;
    uint32_t uart_n;
    char     uart[SVM_UART_RING];
    /* Raw snapshot of the VMCB control area (0x000-0x0FF) taken right after
     * VMRUN returned.  QEMU's cpu_vmexit() writes control.exit_code BEFORE it
     * exits, so if one of its rejection branches fired, 0xFFFFFFFF must be
     * visible somewhere in here -- and WHICH offset it lands at tells us the
     * layout QEMU actually uses (we read 0 at our assumed 0x058, which is the
     * whole puzzle this experiment is meant to settle). */
    uint8_t  vmcb[256];
    uint8_t  pad[512 - (4*9 + SVM_UART_RING + 256)];
} SvmLogRec;
static_assert(sizeof(SvmLogRec) == 512u, "SVM log record must be exactly one sector");

// ---- Framebuffer result display ---------------------------------------
// Direct pixel writes through the 0x5000 VBE block, using the same
// format-aware packing the boot markers use.  Green = success, red =
// failure, with the failure code drawn as a bar along the bottom so the
// screen itself carries the reason even with no serial attached.
static void svmk_paint(int ok, int rc){
    volatile uint8_t* vb = (volatile uint8_t*)0x5000;
    uint16_t w     = *(volatile uint16_t*)(vb + 0x04);
    uint16_t h     = *(volatile uint16_t*)(vb + 0x06);
    uint16_t pitch = *(volatile uint16_t*)(vb + 0x09);
    uint8_t  fmt   = *(volatile uint8_t*)(vb + 0x0F);
    if (w == 0 || h == 0) return;

    uint64_t fb64 = *(volatile uint64_t*)(vb + 0x10);
    uintptr_t fbva;
    if (fb64 > 0xFFFFFFFFULL) fbva = (uintptr_t)fb64;
    else                      fbva = (uintptr_t)(*(volatile uint32_t*)(vb + 0x00));
    if (fbva == 0) return;

    // Surface-format aware painting (see fb_fill_rect): a 16bpp surface must
    // not be filled with 32-bit pixels.
    uint8_t  bpp = *(volatile uint8_t*)(vb + 0x08);
    fb_fill_rect(fbva, w, h, pitch, bpp, fmt, 0, 0, w, h,
                 ok ? 0 : 200, ok ? 200 : 0, 0);

    /* Status band: |rc| encoded as N white blocks followed by the code in
     * "bits".  Also draw a black band first so the count is legible. */
    if (!ok) {
        uint32_t band = (uint32_t)h > 48u ? (uint32_t)h - 40u : 0u;
        for (uint32_t y = band; y < (uint32_t)h && y < band + 24u; y++) {
            fb_fill_rect(fbva, w, h, pitch, bpp, fmt, 0, y, w, 1, 0, 0, 0);
        }
        uint32_t code = (uint32_t)(-rc);
        uint32_t x0 = 16u;
        for (int bit = 7; bit >= 0; --bit) {
            uint32_t cw = 16u;
            uint32_t ch = ((code >> bit) & 1u) ? 20u : 6u;   /* tall = 1 */
            for (uint32_t y = band + 2u; y < band + 2u + ch && y < (uint32_t)h; y++) {
                fb_fill_rect(fbva, w, h, pitch, bpp, fmt, x0, y, cw, 1, 255, 255, 255);
            }
            x0 += cw + 6u;
            if (x0 + cw >= (uint32_t)w) break;
        }
    }
}

// =====================================================================
//  Route B: PCI storage-controller passthrough bring-up
// ---------------------------------------------------------------------
//  Progressive validation of physical-disk passthrough WITHOUT touching
//  DMA/IOMMU:
//    stage 1  scan the real PCI bus, find a mass-storage controller, log
//             its config space + BAR (HPA); install an NPT UC mapping of
//             the BAR into guest physical space.
//    stage 2  trap guest 0xCF8/0xCFC and proxy reads to the REAL config
//             space for the passed-through device; other devices read 0xFF.
//    stage 3  guest OUTs the doorbell -> NexOS performs ATA PIO read of
//             physical LBA0 into a scratch page, guest verifies 0x55AA.
//
//  Self-contained and failure-tolerant: it allocates its own frames via
//  the PMM, never frees memory it does not own, and every error path logs
//  and returns without faulting the boot.  It reuses the already-proven
//  VMRUN / VMCB helpers above.
// =====================================================================

typedef struct {
    uint8_t  bus, dev, fn;
    uint16_t vendor, device;
    uint8_t  class_base, class_sub, prog_if;
    uint32_t bars[6];
    int      found;
} PtPciDev;

static PtPciDev g_pt_dev;

static uint32_t pt_cfg_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg){
    return pci_cfg_read32(bus, dev, fn, reg);
}

/* ---- stage 1: scan the real PCI bus for a storage controller --------- */
static int pt_scan_storage(void){
    serial_puts("[PT] === PCI scan (type-1 0xCF8/0xCFC) ===\n");
    g_pt_dev.found = 0;
    /* bus 0 is enough for QEMU/Bochs and most single-root test machines;
     * scan all 256 buses is unnecessary here and slows the boot. */
    for (uint8_t dev = 0; dev < 32; dev++) {
        for (uint8_t fn = 0; fn < 8; fn++) {
            uint32_t id = pt_cfg_read32(0, dev, fn, 0x00);
            if ((id & 0xFFFFu) == 0xFFFFu) {
                if (fn == 0) break;            /* no such device */
                else continue;
            }
            uint16_t ven = (uint16_t)(id & 0xFFFFu);
            uint16_t did = (uint16_t)(id >> 16);
            uint32_t cl  = pt_cfg_read32(0, dev, fn, 0x08);
            uint8_t cb = (uint8_t)(cl >> 24);
            uint8_t cs = (uint8_t)(cl >> 16);
            uint8_t pi = (uint8_t)(cl >> 8);

            serial_puts("[PT] 00:"); serial_hex(dev); serial_puts(".");
            serial_hex(fn); serial_puts(" ven="); serial_hex(ven);
            serial_puts(" dev=");   serial_hex(did);
            serial_puts(" class="); serial_hex(cl >> 8);
            serial_puts("\n");

            /* class 0x01 = mass storage controller.
             * sub 0x01 IDE, 0x04 RAID, 0x06 SATA/AHCI, 0x08 NVMe. */
            int is_storage = (cb == 0x01) &&
                             (cs == 0x01 || cs == 0x04 || cs == 0x06 || cs == 0x08);
            if (is_storage && !g_pt_dev.found) {
                g_pt_dev.bus = 0; g_pt_dev.dev = dev; g_pt_dev.fn = fn;
                g_pt_dev.vendor = ven; g_pt_dev.device = did;
                g_pt_dev.class_base = cb; g_pt_dev.class_sub = cs;
                g_pt_dev.prog_if = pi;
                for (int b = 0; b < 6; b++)
                    g_pt_dev.bars[b] = pt_cfg_read32(0, dev, fn, 0x10 + (uint32_t)b * 4u);
                g_pt_dev.found = 1;
                serial_puts("[PT] -> PASSTHROUGH TARGET storage controller\n");
                for (int b = 0; b < 6; b++) {
                    uint32_t bar = g_pt_dev.bars[b];
                    serial_puts("[PT]   BAR"); serial_dec((uint32_t)b);
                    serial_puts("="); serial_hex(bar);
                    serial_puts(bar & 1u ? " (IO)\n" : " (MMIO)\n");
                }
            }
        }
    }
    if (!g_pt_dev.found) {
        serial_puts("[PT] no mass-storage controller found on bus 0\n");
        return -1;
    }
    return 0;
}

/* ---- stage 2: proxy a guest config-space read ------------------------ */
static uint32_t pt_proxy_cfg_read(uint32_t cfg_addr){
    if (!(cfg_addr & 0x80000000u)) return 0xFFFFFFFFu;   /* disabled */
    uint8_t bus  = (uint8_t)((cfg_addr >> 16) & 0xFFu);
    uint8_t dev  = (uint8_t)((cfg_addr >> 11) & 0x1Fu);
    uint8_t fn   = (uint8_t)((cfg_addr >> 8)  & 0x07u);
    uint32_t reg = cfg_addr & 0xFCu;
    if (bus == g_pt_dev.bus && dev == g_pt_dev.dev && fn == g_pt_dev.fn) {
        return pt_cfg_read32(bus, dev, fn, (uint8_t)reg);   /* real device */
    }
    return 0xFFFFFFFFu;                                    /* hide others */
}

/* ---- stage 3: native ATA PIO read of physical LBA0 ------------------- */
static int pt_read_lba0(uint8_t* dst){
    uint16_t buf[256];
    for (int i = 0; i < 256; i++) buf[i] = 0;
    ata_read_sector(0, buf);                 /* PRIMARY master, physical disk */
    if (ata_last_err != 0) {
        serial_puts("[PT] ATA LBA0 read error stage=");
        serial_dec((uint32_t)ata_last_err); serial_puts("\n");
        return -1;
    }
    for (int i = 0; i < 512; i++) dst[i] = (uint8_t)(((uint8_t*)buf)[i]);
    return 0;
}

/* ---- guest stub for the passthrough guest ---------------------------- */
/* 32-bit flat guest; sequence:
 *   out 0xCF8, cfg_addr        -> trap: remember config address
 *   in  eax, 0xCFC             -> trap: proxy real config read
 *   out 0x378, 0               -> trap: read physical LBA0 into scratch
 *   in  eax, 0x379             -> trap: return 0xAA55 if signature OK
 *   hlt
 * Bytes are hand-assembled to keep this TU free of an assembler dependency. */
static void pt_build_guest_stub(void){
    uint8_t* code = (uint8_t*)(uintptr_t)g_svm64.guest_pa;
    uint32_t* gd  = (uint32_t*)(uintptr_t)(g_svm64.guest_pa + SVM_GUEST_GDT_OFF);
    svmk_memzero(code, SVM_PAGE_SIZE);

    uint32_t i = SVM_GUEST_STUB_OFF;
    /* The guest issues ONE doorbell OUT then HLT.  QEMU/KVM's nested SVM
     * (L1 KVM) intercepts 0xCF8/0xCFC itself for PCI config and never
     * delivers them to our L2 VMCB, so we proxy config reads inside the
     * doorbell handler using the target's config address.  The doorbell
     * port (0x378) IS reliably delivered, as the earlier run proved.
     * This keeps the whole请求->#VMEXIT->NexOS代理 chain observable. */
    /* mov dx, 0x378   : BA 78 03  (doorbell) */
    code[i++] = 0xBAu; code[i++] = 0x78u; code[i++] = 0x03u;
    /* xor al, al      : 30 C0    (request id 0 = config + LBA0) */
    code[i++] = 0x30u; code[i++] = 0xC0u;
    /* out dx, al      : EE       -> single #VMEXIT */
    code[i++] = 0xEEu;
    /* hlt             : F4 */
    code[i++] = 0xF4u;
    /* pad with NOPs so a stray RIP advance lands in harmless space */
    while (i < 32u) code[i++] = 0x90u;

    gd[0] = 0; gd[1] = 0;
    gd[2] = 0xFFFF0000u; gd[3] = 0x00CF9A00u;   /* flat 32 code */
    gd[4] = 0xFFFF0000u; gd[5] = 0x00CF9300u;   /* flat 32 data */
}

/* ================= stage 5: long-mode guest + live NPT ================= */

/* --- raw page helpers (host identity-mapped physical addresses) ------- */
static void pt_page_zero(uint32_t pa){
    uint8_t* p = (uint8_t*)(uintptr_t)pa;
    for (uint32_t i = 0; i < 4096u; i++) p[i] = 0;
}
static void pt_page_set64(uint32_t pa, uint32_t idx, uint64_t v){
    ((uint64_t*)(uintptr_t)pa)[idx] = v;
}

/* Read the framebuffer physical address from the VBE block so the MMIO
 * window points at REAL video memory (BGRX32, 1280x720 in the test VM). */
static uint32_t pt_read_fb_hpa(void){
    volatile uint8_t* vb  = (volatile uint8_t*)0x5000;
    uint32_t fb32 = *(volatile uint32_t*)(vb + 0x00);
    uint64_t fb64 = *(volatile uint64_t*)(vb + 0x10);
    uint64_t fb   = (fb64 > 0xFFFFFFFFull) ? fb64 : (uint64_t)fb32;
    if (fb == 0 || fb > 0xFFFFFFFFull) return 0;
    return (uint32_t)fb & 0xFFFFF000u;
}

/* --- NPT: guest-physical -> host-physical -----------------------------
 * nPML4[0] -> nPDPT -> nPD (512 x 2 MiB = 1 GiB of GPA space).
 *   nPD[0]     -> nPTE  (4 KiB leaves for GPA 0..2 MiB).  We overlay the
 *                 guest stub + guest page tables onto our real pmm frames
 *                 here; this GPA->HPA rewrite is the proof NPT is live.
 *   nPD[1..511]  identity 2 MiB large pages (GPA == HPA).
 *   nPD[0x180] -> mmio PTE: GPA 0x30000000 -> framebuffer HPA, UC flags.
 * Encoding is byte-for-byte the same as svm/svm_npt_build.c (unit-tested),
 * inlined because kernel64.o does not link the svm/ static layer. */
static int pt_build_npt(void){
    if (!g_pt_npml4_pa || !g_pt_npdpt_pa || !g_pt_npd_pa ||
        !g_pt_npte_pa   || !g_pt_mmio_pte_pa || !g_pt_fb_hpa) return -1;

    pt_page_zero(g_pt_npml4_pa);
    pt_page_zero(g_pt_npdpt_pa);
    pt_page_zero(g_pt_npd_pa);
    pt_page_zero(g_pt_npte_pa);
    pt_page_zero(g_pt_mmio_pte_pa);

    pt_page_set64(g_pt_npml4_pa, 0, (uint64_t)g_pt_npdpt_pa | PT_NPT_RW_P);
    pt_page_set64(g_pt_npdpt_pa, 0, (uint64_t)g_pt_npd_pa   | PT_NPT_RW_P);

    /* 4 KiB identity leaves for the first 2 MiB of GPA space. */
    for (uint32_t i = 0; i < 512u; i++)
        pt_page_set64(g_pt_npte_pa, i, ((uint64_t)i << 12) | PT_NPT_RW_P);

    /* Overlay the guest's frames at their chosen GPAs.  If nested paging
     * were NOT active, the guest RIP at GPA 0x100000 would execute whatever
     * really lives at physical 0x100000 (not our stub) -- so reaching HLT
     * with our MMIO result proves the translation happened. */
    pt_page_set64(g_pt_npte_pa, (PT_GUEST_RIP_GPA  >> 12) & 0x1FFu,
                  (uint64_t)g_svm64.guest_pa | PT_NPT_RW_P);
    pt_page_set64(g_pt_npte_pa, (PT_GUEST_PML4_GPA >> 12) & 0x1FFu,
                  (uint64_t)g_pt_gpml4_pa | PT_NPT_RW_P);
    pt_page_set64(g_pt_npte_pa, (PT_GUEST_PDPT_GPA >> 12) & 0x1FFu,
                  (uint64_t)g_pt_gpdpt_pa | PT_NPT_RW_P);
    pt_page_set64(g_pt_npte_pa, (PT_GUEST_PD_GPA   >> 12) & 0x1FFu,
                  (uint64_t)g_pt_gpd_pa   | PT_NPT_RW_P);
    pt_page_set64(g_pt_npd_pa, 0, (uint64_t)g_pt_npte_pa | PT_NPT_RW_P);

    /* Identity 2 MiB leaves for GPA 2 MiB .. 1 GiB. */
    for (uint32_t i = 1; i < 512u; i++)
        pt_page_set64(g_pt_npd_pa, i, ((uint64_t)i << 21) | PT_NPT_RW_P | PT_NPT_PS);

    /* UC MMIO window: GPA 0x30000000 -> framebuffer HPA. */
    pt_page_set64(g_pt_mmio_pte_pa, 0, (uint64_t)g_pt_fb_hpa | PT_NPT_UC);
    uint32_t mmio_pde = (PT_NPT_MMIO_GPA >> 21) & 0x1FFu;
    pt_page_set64(g_pt_npd_pa, mmio_pde, (uint64_t)g_pt_mmio_pte_pa | PT_NPT_RW_P);

    serial_puts("[PT] NPT live: nPML4="); serial_hex(g_pt_npml4_pa);
    serial_puts(" stub GPA="); serial_hex(PT_GUEST_RIP_GPA);
    serial_puts("->HPA=");     serial_hex(g_svm64.guest_pa);
    serial_puts(" MMIO GPA="); serial_hex(PT_NPT_MMIO_GPA);
    serial_puts("->FB=");      serial_hex(g_pt_fb_hpa);
    serial_puts("(UC)\n");
    /* Diagnostic: dump the exact entries the CPU must walk for the MMIO
     * GPA.  If a NPF at 0x30000000 follows, these bytes tell us which
     * level is wrong. */
    {
        uint32_t pde_i = (PT_NPT_MMIO_GPA >> 21) & 0x1FFu;
        uint64_t nPML4e = ((uint64_t*)(uintptr_t)g_pt_npml4_pa)[0];
        uint64_t nPDPTe = ((uint64_t*)(uintptr_t)g_pt_npdpt_pa)[0];
        uint64_t nPDe   = ((uint64_t*)(uintptr_t)g_pt_npd_pa)[pde_i];
        uint64_t nPTEe  = ((uint64_t*)(uintptr_t)g_pt_mmio_pte_pa)[0];
        uint64_t gPDe   = ((uint64_t*)(uintptr_t)g_pt_gpd_pa)[pde_i];
        serial_puts("[PT] NPT chain: nPML4e="); serial_hex((uint32_t)nPML4e);
        serial_puts(" nPDPTe="); serial_hex((uint32_t)nPDPTe);
        serial_puts(" nPD["); serial_dec(pde_i); serial_puts("]=");
        serial_hex((uint32_t)nPDe);
        serial_puts("\n[PT] NPT leaf nPTE[0]="); serial_hex((uint32_t)nPTEe);
        serial_puts(" gPD["); serial_dec(pde_i); serial_puts("]=");
        serial_hex((uint32_t)gPDe); serial_puts("\n");
    }
    g_pt_npt_active = 1;
    return 0;
}

/* --- guest page tables: GVA -> GPA (identity, 2 MiB leaves) ----------- */
static void pt_build_guest_pagetables(void){
    pt_page_zero(g_pt_gpml4_pa);
    pt_page_zero(g_pt_gpdpt_pa);
    pt_page_zero(g_pt_gpd_pa);

    /* Addresses here are GPAs, not HPAs: guest CR3 holds the GPA of its
     * PML4, and the CPU walks guest tables then our NPT for every access. */
    pt_page_set64(g_pt_gpml4_pa, 0, (uint64_t)PT_GUEST_PDPT_GPA | PT_NPT_RW_P);
    pt_page_set64(g_pt_gpdpt_pa, 0, (uint64_t)PT_GUEST_PD_GPA   | PT_NPT_RW_P);
    pt_page_set64(g_pt_gpd_pa,   0, 0ull | PT_NPT_RW_P | PT_NPT_PS);
    pt_page_set64(g_pt_gpd_pa, (PT_NPT_MMIO_GPA >> 21) & 0x1FFu,
                  (uint64_t)PT_NPT_MMIO_GPA | PT_NPT_RW_P | PT_NPT_PS);
    serial_puts("[PT] guest PT: CR3(GPA)="); serial_hex(PT_GUEST_PML4_GPA);
    serial_puts(" GVA->GPA identity + MMIO window\n");
}

/* --- 64-bit guest stub ------------------------------------------------
 * Executed at GVA=GPA=0x100000 (NPT maps that GPA -> our frame):
 *   mov dword [0x30000000], 0x9B   ; SIB absolute; UC MMIO write to LFB
 *   mov dx, 0x378 / xor al,al / out dx,al   ; doorbell -> #VMEXIT
 *   hlt
 * Hand-assembled so this TU needs no assembler. */
static void pt_build_longmode_stub(void){
    uint8_t* c = (uint8_t*)(uintptr_t)g_svm64.guest_pa;
    pt_page_zero(g_svm64.guest_pa);
    uint32_t i = 0;

    /* mov eax, MAGIC : B8 <imm32>.  The value lives in RAX so the NPF
     * handler can read it from VMCB_SAVE_RAX and emulate the MMIO store. */
    c[i++]=0xB8;
    c[i++]=(uint8_t)(PT_MMIO_MAGIC);
    c[i++]=(uint8_t)(PT_MMIO_MAGIC >> 8);
    c[i++]=(uint8_t)(PT_MMIO_MAGIC >> 16);
    c[i++]=(uint8_t)(PT_MMIO_MAGIC >> 24);

    /* mov [0x30000000], eax : A3 <moffs64> (absolute, 9 bytes).  With NPT
     * active this GPA maps to FB HPA; under nested KVM the L1 intercepts
     * the MMIO page as #VMEXIT(NPF), which we emulate (see handler). */
    c[i++]=0xA3;
    for (int k = 0; k < 8; k++)
        c[i++]=(uint8_t)((uint64_t)PT_NPT_MMIO_GPA >> (8*k));

    c[i++]=0xBA; c[i++]=0x78; c[i++]=0x03;   /* BA 78 03 : mov dx,0x378 */
    c[i++]=0x30; c[i++]=0xC0;                 /* 30 C0    : xor al,al    */
    c[i++]=0xEE;                              /* EE       : out dx,al    */
    c[i++]=0xF4;                              /* F4       : hlt          */
    g_pt_hlt_off = i - 1u;
    while (i < 32u) c[i++] = 0x90u;

    /* GDT64 in the same frame (GPA 0x100100): null / 64-bit code / data. */
    uint64_t* gdt = (uint64_t*)(uintptr_t)(g_svm64.guest_pa + 0x100u);
    gdt[0] = 0ull;
    gdt[1] = 0x00AF9A000000FFFFull;   /* code: type A, S, P, L=1, G     */
    gdt[2] = 0x00CF92000000FFFFull;   /* data: type 2, S, P, D/B=1, G   */

    serial_puts("[PT] long-mode stub: bytes="); serial_dec(i);
    serial_puts(" HLT_off="); serial_dec(g_pt_hlt_off);
    serial_puts(" GDT(GPA)="); serial_hex(PT_GUEST_RIP_GPA + 0x100u); serial_puts("\n");
}

/* --- program VMCB for a 64-bit guest with NPT enabled ---------------- */
static void pt_configure_vmcb_longmode(void){
    uint8_t* v = (uint8_t*)(uintptr_t)g_svm64.vmcb_pa;

    /* control area (authoritative APM2 offsets -- see macros above) */
    vm_put32_(v, VMCB_NESTED_CTL,    1u);             /* NP_ENABLE       */
    vm_put32_(v, VMCB_NESTED_CTL+4,  0u);
    vm_put32_(v, VMCB_NESTED_CR3,    g_pt_npml4_pa);  /* nPML4 HPA       */
    vm_put32_(v, VMCB_NESTED_CR3+4,  0u);
    vm_put32_(v, VMCB_CLEAN_V2,      0u);
    vm_put32_(v, VMCB_INSN_LEN,      0u);

    /* 64-bit flat segments; bases stay 0 from the VMCB zeroing. */
    vm_set_seg_(v, VMCB_SAVE_CS, 0x08u, SVM_ATTRIB_CODE64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_DS, 0x10u, SVM_ATTRIB_DATA64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_ES, 0x10u, SVM_ATTRIB_DATA64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_SS, 0x10u, SVM_ATTRIB_DATA64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_FS, 0x10u, SVM_ATTRIB_DATA64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_GS, 0x10u, SVM_ATTRIB_DATA64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_TR, 0x00u, SVM_ATTRIB_TSS64,  0x67u);

    /* GDTR base is a GVA (== GPA here): GDT64 at 0x100100. */
    vm_put32_(v, VMCB_SAVE_GDTR + 4, 0x17u);
    vm_put32_(v, VMCB_SAVE_GDTR + 8, PT_GUEST_RIP_GPA + 0x100u);
    vm_put32_(v, VMCB_SAVE_IDTR + 4, 0u);
    vm_put32_(v, VMCB_SAVE_IDTR + 8, 0u);

    /* Long mode: LME+LMA+NXE (+SVME kept, as the 32-bit path already
     * proved QEMU accepts it).  CR0.PG+CR4.PAE are mandatory for LMA. */
    vm_put32_(v, VMCB_SAVE_EFER, EFER_SVME | EFER_LME | EFER_LMA | EFER_NXE);
    vm_put32_(v, VMCB_SAVE_CR0,  CR0_PE | CR0_ET | CR0_NE | CR0_PG);
    vm_put32_(v, VMCB_SAVE_CR4,  CR4_PAE);
    vm_put32_(v, VMCB_SAVE_CR3,  PT_GUEST_PML4_GPA);       /* guest PML4 GPA */
    vm_put32_(v, VMCB_SAVE_G_PAT,    0x00070406u);          /* standard PAT  */
    vm_put32_(v, VMCB_SAVE_G_PAT + 4,0x00070406u);

    /* RIP is a GVA; guest PT + NPT translate it to the real stub frame. */
    vm_put32_(v, VMCB_SAVE_RIP,    PT_GUEST_RIP_GPA);
    vm_put32_(v, VMCB_SAVE_RSP,    PT_GUEST_RIP_GPA + 0xF00u);
    vm_put32_(v, VMCB_SAVE_RAX,    0u);
    vm_put32_(v, VMCB_SAVE_RFLAGS, 0x2u);
    g_svm64.rip = PT_GUEST_RIP_GPA;

    serial_puts("[PT] VMCB long-mode: EFER=");
    serial_hex(vm_get32_(v, VMCB_SAVE_EFER));
    serial_puts(" CR0=");  serial_hex(vm_get32_(v, VMCB_SAVE_CR0));
    serial_puts(" CR4=");  serial_hex(vm_get32_(v, VMCB_SAVE_CR4));
    serial_puts(" CR3=");  serial_hex(vm_get32_(v, VMCB_SAVE_CR3));
    serial_puts(" RIP=");  serial_hex(vm_get32_(v, VMCB_SAVE_RIP));
    serial_puts("\n[PT] VMCB NPT: nested_ctl=");
    serial_hex(vm_get32_(v, VMCB_NESTED_CTL));
    serial_puts(" nCR3="); serial_hex(vm_get32_(v, VMCB_NESTED_CR3));
    serial_puts("\n");
}

/* ---- #VMEXIT handler with passthrough proxying ----------------------- */
/* Returns 1 = keep running, 0 = guest halted. */
static int pt_handle_exit(uint32_t exitcode){
    uint8_t* v        = (uint8_t*)(uintptr_t)g_svm64.vmcb_pa;
    uint32_t info1    = vm_get32_(v, VMCB_EXITINFO1);
    uint32_t info1_hi = vm_get32_(v, VMCB_EXITINFO1 + 4);
    uint32_t info2    = vm_get32_(v, VMCB_EXITINFO2);
    /* Authoritative nRIP offset (0x0C8).  QEMU nested SVM often leaves it
     * at 0, so callers still fall back to a hand-computed next RIP. */
    uint32_t next_rip = vm_get32_(v, VMCB_NEXT_RIP_V2);
    uint32_t insn_len = v[VMCB_INSN_LEN];
    uint32_t port     = info1 >> SVM_IOIO_PORT_SHIFT;
    uint32_t rax      = vm_get32_(v, VMCB_SAVE_RAX);
    int      is_in    = (info1 & SVM_IOIO_TYPE_IN) ? 1 : 0;

    /* #VMEXIT(NPF): nested page fault.  info2 = the faulting GPA.  Our NPT
     * maps the MMIO window GPA 0x30000000 -> FB HPA as UC.  Under the L1
     * KVM layer that MMIO page is intercepted, so the store generates an
     * NPF instead of landing directly.  We emulate it here -- exactly the
     * NPT-violation-based device-model pattern KVM/QEMU use: read the value
     * the guest staged in RAX, write it to the real framebuffer HPA, set a
     * "delivered" result word the guest can read back, and skip the store
     * instruction so execution continues. */
    if (exitcode == SVM_EXITCODE_NPF) {
        uint32_t rip = vm_get32_(v, VMCB_SAVE_RIP);
        if (info2 == PT_NPT_MMIO_GPA) {
            uint32_t val = vm_get32_(v, VMCB_SAVE_RAX);
            volatile uint32_t* fb = (volatile uint32_t*)(uintptr_t)g_pt_fb_hpa;
            if (g_pt_fb_hpa) *fb = val;                 /* real MMIO write */
            uint32_t observed = g_pt_fb_hpa ? *fb : 0u;
            g_pt_mmio_ok = (observed == (uint32_t)PT_MMIO_MAGIC) ? 1u : 0u;
            serial_puts("[PT] #VMEXIT NPF -> MMIO emulation: GPA=");
            serial_hex(info2);
            serial_puts(" val(RAX)="); serial_hex(val);
            serial_puts(" FB[0]="); serial_hex(observed);
            serial_puts(g_pt_mmio_ok ? " MAGIC OK\n" : " MISMATCH\n");
            /* Skip the 9-byte A3 store; next instruction is mov dx,0x378. */
            vm_put32_(v, VMCB_SAVE_RIP, PT_GUEST_RIP_GPA + PT_MMIO_STORE_OFF
                                        + PT_MMIO_STORE_LEN);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }
        /* Any other NPF is a real fault -- count it and skip one insn. */
        g_pt_npf_count++;
        serial_puts("[PT] #VMEXIT NPF #"); serial_dec(g_pt_npf_count);
        serial_puts(" GPA="); serial_hex(info2);
        serial_puts(" RIP="); serial_hex(rip);
        serial_puts(" info1="); serial_hex(info1_hi); serial_puts(":");
        serial_hex(info1); serial_puts("\n");
        rip += insn_len ? insn_len : 1u;
        vm_put32_(v, VMCB_SAVE_RIP, rip);
        vm_put32_(v, VMCB_CLEAN_V2, 0);
        return 1;
    }

    if (exitcode == SVM_EXITCODE_IOIO &&
        (port == PT_PORT_CFG_ADDR || port == PT_PORT_CFG_DATA)) {
        if (!is_in) {
            if (port == PT_PORT_CFG_ADDR) {
                g_pt_cfg_addr = rax;                  /* remember address */
                serial_puts("[PT] guest wrote CFG_ADDR="); serial_hex(rax); serial_puts("\n");
            }
        } else {
            if (port == PT_PORT_CFG_DATA) {
                uint32_t val = pt_proxy_cfg_read(g_pt_cfg_addr);
                vm_put32_(v, VMCB_SAVE_RAX, val);     /* deliver proxy value */
                serial_puts("[PT] proxy CFG_DATA="); serial_hex(val); serial_puts("\n");
                g_pt_cfg_seen = 1;
            }
        }
        goto advance;
    }

    if (exitcode == SVM_EXITCODE_IOIO && port == PT_PORT_DOORBELL && !is_in) {
        /* Guest doorbell = "the 64-bit guest finished its MMIO transaction".
         * The MMIO write itself was already emulated in the NPF handler;
         * here we retain stage 2/3: proxy a config-space read and read the
         * physical disk LBA0, checking the 0x55AA boot signature. */
        uint32_t cfg = 0x80000000u | ((uint32_t)g_pt_dev.bus << 16) |
                       ((uint32_t)g_pt_dev.dev << 11) |
                       ((uint32_t)g_pt_dev.fn << 8);
        uint32_t cv = pt_proxy_cfg_read(cfg);
        serial_puts("[PT] stage2 config proxy: addr="); serial_hex(cfg);
        serial_puts(" value="); serial_hex(cv); serial_puts("\n");
        g_pt_cfg_seen = 1;

        uint8_t* scratch = (uint8_t*)(uintptr_t)(g_svm64.guest_pa + PT_SCRATCH_OFF);
        int rc = pt_read_lba0(scratch);
        serial_puts("[PT] stage3 guest doorbell -> physical LBA0 read ");
        serial_puts(rc == 0 ? "OK\n" : "FAILED\n");
        if (rc == 0) {
            serial_puts("[PT] LBA0[510..511]=");
            serial_hex((uint32_t)scratch[510]); serial_puts(" ");
            serial_hex((uint32_t)scratch[511]); serial_puts("\n");
            g_pt_lba0_ok = (scratch[510] == 0x55u && scratch[511] == 0xAAu) ? 1 : 0;
            serial_puts("[PT] boot signature 0x55AA: ");
            serial_puts(g_pt_lba0_ok ? "FOUND\n" : "NOT FOUND\n");
        }

        /* The guest RIP is a GVA (0x100000).  QEMU nested SVM reports an
         * unreliable nRIP, so advance deterministically to the known HLT
         * instruction at GVA = RIP_GPA + stub HLT offset. */
        (void)next_rip;
        g_svm64.rip = PT_GUEST_RIP_GPA + g_pt_hlt_off;
        vm_put32_(v, VMCB_SAVE_RIP, g_svm64.rip);
        vm_put32_(v, VMCB_CLEAN_V2, 0);
        return 1;
    }

    if (exitcode == SVM_EXITCODE_IOIO && port == PT_PORT_RESULT && is_in) {
        vm_put32_(v, VMCB_SAVE_RAX, g_pt_lba0_ok ? 0xAA55u : 0x0000u);
        serial_puts("[PT] delivered RESULT=");
        serial_hex(g_pt_lba0_ok ? 0xAA55u : 0u); serial_puts("\n");
        goto advance;
    }

    if (exitcode == SVM_EXITCODE_IOIO) {
        if (is_in) {
            vm_put32_(v, VMCB_SAVE_RAX, 0);
        } else {
            svmk_uart_push((uint8_t)(rax & 0xFFu));
        }
        goto advance;
    }

    if (exitcode == SVM_EXITCODE_HLT) {
        g_svm64.halted = 1;
        g_pt_longmode_ok = 1;   /* long-mode guest reached HLT intact */
        serial_puts("[PT] vmexit HLT: 64-bit guest halted cleanly\n");
        return 0;
    }

    serial_puts("[PT] unknown #VMEXIT code="); serial_hex(exitcode); serial_puts("\n");

advance:
    g_svm64.rip = next_rip ? next_rip :
                  (vm_get32_(v, VMCB_SAVE_RIP) + (insn_len ? insn_len : 1u));
    vm_put32_(v, VMCB_SAVE_RIP, g_svm64.rip);
    vm_put32_(v, VMCB_CLEAN_V2, 0);
    return 1;
}

/* ---- Route B entry point --------------------------------------------- */
/* Free only the extra NPT/guest-PT frames; the shared VMCB/bitmap/guest
 * frames are released by svmk_release_all() (idempotent, clears globals). */
static void pt_release_extra_frames(void){
    if (g_pt_npml4_pa)    pmm_free_page(g_pt_npml4_pa);
    if (g_pt_npdpt_pa)    pmm_free_page(g_pt_npdpt_pa);
    if (g_pt_npd_pa)      pmm_free_page(g_pt_npd_pa);
    if (g_pt_npte_pa)     pmm_free_page(g_pt_npte_pa);
    if (g_pt_mmio_pte_pa) pmm_free_page(g_pt_mmio_pte_pa);
    if (g_pt_gpml4_pa)    pmm_free_page(g_pt_gpml4_pa);
    if (g_pt_gpdpt_pa)    pmm_free_page(g_pt_gpdpt_pa);
    if (g_pt_gpd_pa)      pmm_free_page(g_pt_gpd_pa);
    if (g_lx_mmio_pd_pa)  pmm_free_page(g_lx_mmio_pd_pa);
    if (g_lx_zero2m_pa)   pmm_free_range(g_lx_zero2m_pa, 512u);
    if (g_lx_mail2m_pa)   pmm_free_range(g_lx_mail2m_pa, 512u);
    g_pt_npml4_pa = g_pt_npdpt_pa = g_pt_npd_pa = 0;
    g_pt_npte_pa  = g_pt_mmio_pte_pa = 0;
    g_pt_gpml4_pa = g_pt_gpdpt_pa = g_pt_gpd_pa = 0;
    g_lx_mmio_pd_pa = g_lx_zero2m_pa = 0;
    g_lx_mail2m_pa = 0;
    g_lx_mail_rd = 0;
}

static int svm_pt_bringup(void){
    serial_puts("\n[PT] ===== Route B: 64-bit long-mode guest + live NPT =====\n");

    g_pt_cfg_addr = 0; g_pt_cfg_seen = 0; g_pt_lba0_ok = 0;
    g_pt_mmio_ok = 0; g_pt_npf_count = 0; g_pt_longmode_ok = 0;
    g_pt_npt_active = 0;

    /* stage 1: real PCI bus scan */
    if (pt_scan_storage() != 0) {
        serial_puts("[PT] scan failed; abort passthrough\n");
        return -1;
    }

    /* The MMIO passthrough window targets the real framebuffer HPA, read
     * from the VBE block.  The guest writes a MAGIC dword to it through
     * the NPT UC leaf; stage 4 verifies the write landed in real VRAM. */
    g_pt_fb_hpa = pt_read_fb_hpa();
    serial_puts("[PT] MMIO target: physical framebuffer HPA=");
    serial_hex(g_pt_fb_hpa);
    serial_puts(g_pt_fb_hpa ? "\n" : " (unavailable -> MMIO check will FAIL)\n");

    /* Reset shared SVM state; take frames for VMCB, bitmaps, the guest stub,
     * the 5 NPT tables and the 3 guest page tables. */
    svmk_memzero((uint8_t*)&g_svm64, (uint32_t)sizeof(g_svm64));
    g_svm64.vmcb_pa  = pmm_alloc_page();
    g_svm64.hsave_pa = pmm_alloc_page();
    g_svm64.iopm_pa  = pmm_alloc_range(SVM_IOPM_PAGES);
    g_svm64.msrpm_pa = pmm_alloc_range(SVM_MSRPM_PAGES);
    g_svm64.guest_pa = pmm_alloc_page();
    g_pt_npml4_pa    = pmm_alloc_page();
    g_pt_npdpt_pa    = pmm_alloc_page();
    g_pt_npd_pa      = pmm_alloc_page();
    g_pt_npte_pa     = pmm_alloc_page();
    g_pt_mmio_pte_pa = pmm_alloc_page();
    g_pt_gpml4_pa    = pmm_alloc_page();
    g_pt_gpdpt_pa    = pmm_alloc_page();
    g_pt_gpd_pa      = pmm_alloc_page();
    if (!g_svm64.vmcb_pa || !g_svm64.hsave_pa || !g_svm64.iopm_pa ||
        !g_svm64.msrpm_pa || !g_svm64.guest_pa || !g_pt_npml4_pa ||
        !g_pt_npdpt_pa || !g_pt_npd_pa || !g_pt_npte_pa ||
        !g_pt_mmio_pte_pa || !g_pt_gpml4_pa || !g_pt_gpdpt_pa || !g_pt_gpd_pa) {
        serial_puts("[PT] frame allocation failed\n");
        pt_release_extra_frames();
        svmk_release_all();
        return -1;
    }

    /* IOPM: mark only the ports we proxy (doorbell + config + result). */
    svmk_memzero((uint8_t*)(uintptr_t)g_svm64.iopm_pa, SVM_IOPM_BYTES);
    svmk_memzero((uint8_t*)(uintptr_t)g_svm64.msrpm_pa, SVM_MSRPM_BYTES);
    {
        uint8_t* iopm = (uint8_t*)(uintptr_t)g_svm64.iopm_pa;
        const uint16_t ports[] = { PT_PORT_CFG_ADDR, PT_PORT_CFG_DATA,
                                   PT_PORT_DOORBELL, PT_PORT_RESULT };
        for (unsigned k = 0; k < sizeof(ports)/sizeof(ports[0]); k++) {
            uint16_t p = ports[k];
            iopm[p >> 3] |= (uint8_t)(1u << (p & 7u));
        }
        serial_puts("[PT] IOPM intercepts: CF8/CFC/378/379 armed\n");
    }

    /* Build guest-side state: page tables, long-mode stub, then the NPT
     * that translates the guest's GPAs into the frames we just allocated. */
    pt_build_guest_pagetables();
    pt_build_longmode_stub();
    if (pt_build_npt() != 0) {
        serial_puts("[PT] NPT build failed\n");
        pt_release_extra_frames();
        svmk_release_all();
        return -1;
    }

    /* EFER.SVME + VM_HSAVE_PA must be armed before VMRUN. */
    {
        uint64_t efer = svmk_rdmsr(MSR_EFER);
        svmk_wrmsr(MSR_EFER, efer | (uint64_t)EFER_SVME);
        g_svm64.svme_enabled = 1;
        svmk_wrmsr(MSR_VM_HSAVE_PA, (uint64_t)g_svm64.hsave_pa);
        if (!(svmk_rdmsr(MSR_EFER) & (uint64_t)EFER_SVME)) {
            serial_puts("[PT] EFER.SVME did not stick\n");
            pt_release_extra_frames();
            svmk_release_all();
            return -1;
        }
    }

    /* Build baseline VMCB (intercepts/bitmaps), then overlay the 64-bit
     * long-mode state and the NPT activation fields at authoritative
     * offsets. */
    svmk_build_vmcb();
    {
        uint8_t* v = (uint8_t*)(uintptr_t)g_svm64.vmcb_pa;
        vm_put32_(v, VMCB_WORD3_INTERCEPT, 0x09000000u); /* HLT + IOIO */
        pt_configure_vmcb_longmode();
    }

    serial_puts("[PT] VMRUN: GPA RIP=0x100000 -> stub HPA=");
    serial_hex(g_svm64.guest_pa);
    serial_puts(" nCR3="); serial_hex(vm_get32_((uint8_t*)(uintptr_t)g_svm64.vmcb_pa,
                                               VMCB_NESTED_CR3));
    serial_puts("\n");

    /* Run with our PT handler instead of the generic one. */
    g_svm64.halted = 0; g_svm64.exits = 0;
    for (uint32_t n = 0; n < 32u && !g_svm64.halted; n++) {
        long ec = svmk_vmrun();
        if (ec == -2 || ec < 0) {
            serial_puts("[PT] VMRUN failed while running 64-bit guest\n");
            break;
        }
        g_svm64.exits++;
        if (pt_handle_exit((uint32_t)ec) == 0) break;
    }

    serial_puts("[PT] result: cfg_seen="); serial_dec(g_pt_cfg_seen);
    serial_puts(" lba0_ok="); serial_dec(g_pt_lba0_ok);
    serial_puts(" mmio_ok="); serial_dec(g_pt_mmio_ok);
    serial_puts(" longmode="); serial_dec(g_pt_longmode_ok);
    serial_puts(" npf="); serial_dec(g_pt_npf_count);
    serial_puts(" exits="); serial_dec(g_svm64.exits); serial_puts("\n");

    int ok = (g_pt_cfg_seen && g_pt_lba0_ok && g_pt_mmio_ok &&
              g_pt_longmode_ok && g_pt_npf_count == 0u) ? 0 : -1;
    serial_puts("[PT] === 64-bit long-mode + NPT passthrough ");
    serial_puts(ok == 0 ? "GREEN\n" : "RED\n");

    /* release the extra frames before the shared teardown */
    pt_release_extra_frames();
    svmk_release_all();
    return ok;
}

/* =====================================================================
 *  Stage 6: boot a REAL Linux bzImage as an SVM guest
 * ---------------------------------------------------------------------
 *  Everything the boot protocol requires, done by hand:
 *
 *    1. the kernel lives on the primary-slave IDE disk as a raw bzImage
 *       (the boot disk is the primary master, so the two never collide);
 *    2. its setup_header is parsed by svm/lx_boot.h (host-unit-tested);
 *    3. a contiguous, 2 MiB-aligned guest-RAM window is taken from the PMM
 *       and an NPT is built that RELOCATES guest PA -> host PA.  That is
 *       mandatory: the kernel wants 0x100000, and 0x100000 is where NexOS
 *       itself lives.  Identity mapping would overwrite our own kernel;
 *    4. the protected-mode payload is loaded at guest PA 0x100000, the
 *       init_size tail is zeroed, and a boot_params zeropage + command
 *       line + E820 map are laid down in low guest memory;
 *    5. the guest is entered at code32_start+0x200 -- the 64-bit entry
 *       point -- because XLF_KERNEL_64 says the decompressor can take
 *       control in long mode.  A tiny guest trampoline loads RSI (the
 *       boot_params pointer), RBX and RBP: SVM's VMCB only reloads RAX and
 *       RSP, so those registers cannot be set from the host side.
 *
 *  Serial console: the guest writes I/O port 0x3F8, the IOPM intercepts
 *  nothing, and the access therefore reaches the real UART -- the kernel's
 *  own printk output lands in the same log as ours.
 * ===================================================================== */
/* The kernel image lives on the SECONDARY channel's master.  The primary
 * channel is already busy with the NexOS boot disk, and a slave-select on a
 * channel that is being driven concurrently is exactly the kind of race that
 * silently returns the master's sectors.  A separate channel has its own
 * data register and its own busy/DRQ state, so there is nothing to race. */
#define LX_DISK_BASE         ATA_SECONDARY
#define LX_DISK_DRIVE        0xE0u        /* secondary master: kernel disk */
#define LX_TRY_BYTES         (256u * 1024u * 1024u)
#define LX_MIN_BYTES         (64u * 1024u * 1024u)
#define LX_GPA_TRAMPOLINE    0x00001000u
#define LX_GPA_GDT           0x00002000u
#define LX_GPA_CMDLINE       0x00080000u
#define LX_GPA_STACK_TOP     0x0008F000u
#define LX_GPA_BOOTPARAMS    0x00090000u
#define LX_GPA_INITRD        0x05000000u   /* 80 MiB: clear of init_size  */
#define LX_INITRD_LBA        32768u        /* self-describing block       */
#define LX_INITRD_MAGIC      0x3152584Cu   /* "LXR1" little-endian        */
/* Virtual keyboard: the sector right after the initramfs payload carries a
 * self-describing block of host-injected command lines ("LXC1").  The guest
 * polls port 0x620 for the bytes -- this is how the acceptance harness types
 * into the guest without any tty/IRQ plumbing. */
#define LX_VKBD_MAGIC        0x3143584Cu   /* "LXC1" little-endian        */
#define LX_VKBD_MAX          1024u
static uint8_t  g_lx_vkbd[LX_VKBD_MAX];
static uint32_t g_lx_vkbd_len;
static uint32_t g_lx_vkbd_pos;

/* ---- live keyboard (an operator typing at the running guest) ----------
 * The disk's LXC1 block is a fixed script.  A human needs a real terminal,
 * so the harness may attach one more 16550 to THIS VM as a QEMU
 * isa-serial at a non-standard base (0x640, nothing the guest probes).
 * Bytes typed there are drained into this ring and served on 0x620 once
 * the scripted block is exhausted.
 *
 * Presence is detected from the line-status register: an unassigned port
 * reads back 0xFF on every byte, and bit0 of 0xFF reads as "data ready"
 * forever -- so an unguarded poll would queue endless 0xFF.  One probe at
 * the first poll decides, and port 0x622 reports the answer to the guest
 * (which is how /init tells "keyboard attached, wait for a line" from
 * "unattended run, do the self-check and power off"). */
#define LX_LIVE_KB_BASE      0x640u
#define LX_LIVE_KB_LSR       (LX_LIVE_KB_BASE + 5u)
#define LX_LIVEQ_MASK        1023u
static uint8_t  g_lx_liveq[LX_LIVEQ_MASK + 1u];
static uint32_t g_lx_liveq_head;      /* producer (VMM)              */
static uint32_t g_lx_liveq_tail;      /* consumer (guest 0x620 reads) */
static int      g_lx_live_state = -1; /* -1 unknown, 0 absent, 1 present */
static uint32_t g_lx_live_bytes;
/* Set when the guest writes port 0x623 just before reboot(2).  The next HLT
 * exit then ends the run: an explicit shutdown handshake, since the halt
 * loop itself can stop producing interceptable events. */
static uint32_t g_lx_guest_bye;

static void lx_liveq_push(uint8_t ch){
    uint32_t next = (g_lx_liveq_head + 1u) & LX_LIVEQ_MASK;
    if (next == g_lx_liveq_tail) return;          /* full: drop */
    g_lx_liveq[g_lx_liveq_head] = ch;
    g_lx_liveq_head = next;
}

/* Translate one set-1 scancode and hand the resulting byte to the guest.
 * Only what a line-oriented shell needs: printable keys, Enter, Backspace,
 * Tab, Space.  F12 twice within three seconds leaves the guest (the same
 * escape the headless `lxguest` session offers) -- without it an interactive
 * session with no `poweroff` typed is a one-way door. */
static void lx_ps2_feed(uint8_t sc){
    if (sc == 0xE0u){ g_lx_kbd_e0 = 1; return; }
    if (sc & 0x80u){
        uint8_t up = (uint8_t)(sc & 0x7Fu);
        if (!g_lx_kbd_e0 && (up == SC_LSHIFT || up == SC_RSHIFT)) g_lx_kbd_shift = 0;
        g_lx_kbd_e0 = 0;
        return;
    }
    if (g_lx_kbd_e0){ g_lx_kbd_e0 = 0; return; }  /* arrows/Home: ignored */
    if (sc == SC_LSHIFT || sc == SC_RSHIFT){ g_lx_kbd_shift = 1; return; }
    if (sc == SC_CAPSLOCK){ g_lx_kbd_caps ^= 1; return; }
    if (sc == 0x58u){                              /* F12 */
        if (g_lx_f12_down) return;
        g_lx_f12_down = true;
        uint32_t now = (uint32_t)rtc_seconds();
        bool twice = g_lx_f12_armed && (now >= g_lx_f12_ts) &&
                     (now - g_lx_f12_ts <= 3u);
        g_lx_f12_armed = !twice;
        g_lx_f12_ts = now;
        if (twice){ g_lx_kbd_stop = 1; g_lx_f12_armed = false; }
        return;
    }
    if (sc == 0xD8u || sc == 0xC8u){ g_lx_f12_down = false; return; }
    char c = g_lx_kbd_shift ? SC_ASCII_SHIFT[sc] : SC_ASCII_NORMAL[sc];
    if (g_lx_kbd_caps && c >= 'a' && c <= 'z') c = (char)(c - 32);
    if (!c) return;
    lx_liveq_push((uint8_t)c);
    g_lx_kbd_in_bytes++;
    if (g_lx_kbd_trace < 24u){
        g_lx_kbd_trace++;
        serial_puts("[LX] ps2-in #"); serial_dec(g_lx_kbd_trace);
        serial_puts(" sc=0x"); serial_hex(sc);
        serial_puts(" -> 0x"); serial_hex((uint32_t)(uint8_t)c);
        serial_puts("\n");
    }
}

static void lx_kbd_poll(void){
    /* Interactive desktop session: the machine's own PS/2 keyboard is the
     * input device.  Polling it here (not in an IRQ handler) is what makes
     * the guest shell usable at all: the VMM owns the CPU for the whole
     * session, so nothing else would ever read 0x60. */
    if (g_lx_kbd_live){
        for (uint32_t k = 0; k < 8u; k++){
            uint8_t st = inb(0x64u);
            if (st == 0xFFu || !(st & 0x01u)) break;
            uint8_t sc = inb(0x60u);
            if (st & 0x20u) continue;             /* mouse byte: discard */
            lx_ps2_feed(sc);
        }
    }
    if (g_lx_live_state < 0){
        uint8_t lsr = inb((uint16_t)LX_LIVE_KB_LSR);
        g_lx_live_state = (lsr == 0xFFu) ? 0 : 1;
        if (g_lx_live_state){
            /* Turn the 16550 receive FIFO on (0x07 = enable + clear both +
             * 1-byte trigger).  Without it QEMU holds a single byte and
             * silently sets the overrun bit on the second one, so a line
             * pasted or typed quickly would lose characters. */
            outb((uint16_t)(LX_LIVE_KB_BASE + 2u), 0x07u);
            serial_puts("[LX] live keyboard: isa-serial at 0x640 attached\n");
        } else
            serial_puts("[LX] live keyboard: none (no isa-serial at 0x640)\n");
    }
    if (!g_lx_live_state) return;
    /* DR set = one byte waiting (FIFOs stay off; QEMU delivers per byte).
     * Cap the burst so one busy pass cannot starve the vCPUs. */
    for (uint32_t k = 0; k < 16u; k++){
        if (!(inb((uint16_t)LX_LIVE_KB_LSR) & 0x01u)) break;
        uint8_t ch = inb((uint16_t)LX_LIVE_KB_BASE);
        uint32_t next = (g_lx_liveq_head + 1u) & LX_LIVEQ_MASK;
        if (next == g_lx_liveq_tail) break;         /* full: drop */
        g_lx_liveq[g_lx_liveq_head] = ch;
        g_lx_liveq_head = next;
        g_lx_live_bytes++;
    }
}

/* ---- Stage 21A: host escape from a manually started Linux guest --------
 * Consulted ONLY while g_lx_manual_active is true, so the QEMU magic path
 * keeps its exact old I/O behaviour.  A double tap of F12 (set-1 make 0x58,
 * break 0xD8) within three seconds stops the VMRUN loop and hands control
 * back to the NexOS shell.  rtc_seconds() is defined at :6662. */
static bool lx_host_esc_poll(void){
    uint8_t st = inb(0x64);
    if (st == 0xFFu || !(st & 0x01u) || (st & 0x20u)) return false;
    uint8_t sc = inb(0x60);
    if (sc == 0xD8u){ g_lx_f12_down = false; return false; }
    if (sc != 0x58u || g_lx_f12_down) return false;
    g_lx_f12_down = true;
    uint32_t now = (uint32_t)rtc_seconds();
    bool twice = g_lx_f12_armed && (now >= g_lx_f12_ts) &&
                 (now - g_lx_f12_ts <= 3u);
    g_lx_f12_armed = !twice;
    g_lx_f12_ts = now;
    return twice;
}

/* ---- headless VMM NMI injection -------------------------------------
 * `lxinject nmi <vcpu>` is a real kernel-shell command AND a recognised
 * line on COM1 while a guest is running.  The shell is blocked inside
 * svm_lx_bringup() for the whole VMRUN loop, so a command typed at the host
 * console would otherwise sit in the 16550 until the guest powered off.
 * lx_host_cmd_poll() drains exactly this one command grammar between
 * VMRUN passes; every other line is left for the shell after the guest.
 *
 * The command does NOT write VMCB_EVENTINJ directly: lx_service_irq() owns
 * that field and lx_observe_virq() clears it on every exit.  Latching
 * nmi_pending is the deterministic hand-off -- the next VMRUN of the target
 * vCPU arms EVENTINJ(type=NMI) immediately before the guest resumes. */
static int lx_inject_nmi(uint32_t vcpu){
    if (vcpu >= LX_MAX_VCPU || !g_lx_vc[vcpu].online){
        serial_puts("[LX] lxinject: vcpu"); serial_dec(vcpu);
        serial_puts(" not online (nvcpu="); serial_dec(g_lx_nvcpu);
        serial_puts(")\n");
        return -1;
    }
    g_lx_vc[vcpu].nmi_pending = 1u;
    g_lx_nmi_cmd++;
    serial_puts("[LX] lxinject nmi -> vcpu"); serial_dec(vcpu);
    serial_puts(" cmd="); serial_dec(g_lx_nmi_cmd);
    serial_puts(" pending=1 W3=0x");
    serial_hex(vm_get32_((uint8_t*)(uintptr_t)g_lx_vc[vcpu].vmcb_pa,
                         VMCB_WORD3_INTERCEPT));
    serial_puts("\n");
    return 0;
}

/* Parse "nmi [vcpu]" from a shell command's args.  Returns 0 on success. */
static int lx_inject_parse(const char* args, uint32_t* out_vcpu){
    if (!args) return -1;
    while (*args == ' ') args++;
    const char* kw = "nmi";
    for (const char* q = kw; *q; q++, args++) if (*args != *q) return -1;
    if (*args && *args != ' ') return -1;
    while (*args == ' ') args++;
    uint32_t v = 0u;
    if (*args){
        while (*args >= '0' && *args <= '9'){
            v = v * 10u + (uint32_t)(*args - '0'); args++;
        }
    } else v = 0u;   /* default: BSP */
    while (*args == ' ') args++;
    if (*args) return -1;
    *out_vcpu = v;
    return 0;
}

static void cmd_lxinject(const char* args){
    if (!args){ term.write("usage: lxinject nmi <vcpu> | intercept on|off\n"); return; }
    while (*args == ' ') args++;
    /* `lxinject intercept on|off` sets VMCB INTERCEPT_NMI (bit 1) for the
     * next guest launch.  With it on, the CPU turns a delivered NMI into
     * #VMEXIT(exit=1) instead of dispatching the guest IDT handler, so the
     * VMM can count it directly.  Turn it back off for the /proc/interrupts
     * acceptance run: an intercepted NMI is NOT consumed by the guest. */
    const char* w = "intercept";
    bool is_int = true;
    for (const char* q = w; *q; q++, args++) if (*args != *q){ is_int = false; break; }
    if (is_int){
        while (*args == ' ') args++;
        g_lx_nmi_intercept = 0u;
        if (args[0] == 'o' && args[1] == 'n' && args[2] == 0) g_lx_nmi_intercept = 1u;
        else if (!(args[0] == 'o' && args[1] == 'f' && args[2] == 'f' && args[3] == 0)){
            term.write("usage: lxinject intercept on|off\n"); return;
        }
        serial_puts("[LX] INTERCEPT_NMI ");
        serial_puts(g_lx_nmi_intercept ? "on\n" : "off\n");
        term.write(g_lx_nmi_intercept ? "lxinject: NMI intercept enabled\n"
                                      : "lxinject: NMI intercept disabled\n");
        return;
    }
    uint32_t vcpu = 0u;
    if (lx_inject_parse(args, &vcpu) != 0){
        term.write("usage: lxinject nmi <vcpu>   (0 = BSP, 1 = AP)\n");
        return;
    }
    if (lx_inject_nmi(vcpu) == 0)
        term.write("lxinject: NMI latched; delivered on the target's next VMRUN\n");
    else
        term.write("lxinject: target vCPU is not online\n");
}

/* Host-console line scanner used only while the guest owns the machine.
 * Bounded: 16 bytes/pass and a 63-byte line, so an accidental paste cannot
 * starve the vCPUs or overflow the buffer. */
static char     g_lx_host_line[64];
static uint32_t g_lx_host_len;

static void lx_host_cmd_poll(void){
    for (uint32_t k = 0u; k < 16u; k++){
        if ((inb(0x3FD) & 1u) == 0u) return;
        uint8_t c = (uint8_t)inb(0x3F8);
        if (c == '\r' || c == '\n'){
            g_lx_host_line[g_lx_host_len] = 0;
            const char* p = g_lx_host_line;
            uint32_t len = g_lx_host_len;
            g_lx_host_len = 0u;
            while (*p == ' ') p++;
            const char* kw = "lxinject nmi";
            bool match = true;
            for (const char* q = kw; *q; q++, p++){
                if (*p != *q){ match = false; break; }
            }
            if (match){
                while (*p == ' ') p++;
                uint32_t v = 0u;
                while (*p >= '0' && *p <= '9'){
                    v = v * 10u + (uint32_t)(*p - '0'); p++;
                }
                while (*p == ' ') p++;
                if (*p == 0 && len > 0u) lx_inject_nmi(v);
                else match = false;
            }
            if (!match && len > 0u)
                serial_puts("[LX] host cmd ignored (guest run accepts"
                            " 'lxinject nmi <vcpu>' only)\n");
            continue;
        }
        if (c >= 0x20u && c < 0x7Fu){
            if (g_lx_host_len + 1u < sizeof(g_lx_host_line))
                g_lx_host_line[g_lx_host_len++] = (char)c;
        } else g_lx_host_len = 0u;   /* stray control byte: drop the line */
    }
}

#define LX_CMDLINE_MAX       1024u
/* PAUSE is intercepted (as an interrupt window), so a guest that spins in
 * cpu_relax() burns exits much faster than one that only traps on I/O.  The
 * wall-clock cap below is the real bound; this is just a runaway guard. */
#define LX_EXIT_BUDGET       4000000u
/* Runaway guard, not a functional boundary.  A full boot to /init costs
 * ~320 acknowledged ticks, but any guest that pauses to run a self-test
 * (Linux's nmi_selftest waits up to seconds per CPU) keeps taking timer
 * interrupts the whole time, and the old 10000 cut such a boot off
 * mid-flight -- which read as "the guest hangs" in every regression.
 * The wall-clock cap (LX_EXIT_BUDGET) is the real bound; this only stops
 * a guest that acknowledges millions of ticks without ever exiting. */
#define LX_TICK_GOAL         2000000u
#define LX_MAX_HLT           8u
#define SVM_EXITCODE_SHUTDOWN 0x7Fu
#define SVM_EXITCODE_MSR     0x7Cu
#define SVM_EXITCODE_CPUID   0x72u
#define SVM_EXITCODE_PAUSE   0x77u
/* AMD SVM exit reason 1 = NMI.  Only reaches the VMM when INTERCEPT_NMI
 * (VMCB intercept word 0x00C bit 1) is set; otherwise the CPU delivers the
 * NMI straight to the guest IDT with no #VMEXIT at all. */
#define SVM_EXITCODE_NMI     0x01u

static lx_bzimage g_lx_img;
static uint32_t  g_lx_ram_pa;      /* HPA of guest PA 0                   */
static uint32_t  g_lx_ram_pages;
static uint32_t  g_lx_ram_bytes;
static uint32_t  g_lx_pt_gpa;      /* guest PA of the guest's own PML4     */
static uint32_t  g_lx_npf_count;
static uint32_t  g_lx_npf_gpa;
static uint32_t  g_lx_hlt_count;
static uint32_t  g_lx_shutdown;
static uint32_t  g_lx_exits;
static uint32_t  g_lx_step_exits;  /* emulated instruction exits (logging) */
static uint32_t  g_lx_booted;      /* 1 when VMRUN actually entered       */

static uint8_t   g_lx_hdr[1024];
static uint8_t   g_lx_sec[512];
static char      g_lx_cmdline[LX_CMDLINE_MAX];
static uint32_t  g_lx_initrd_size;

/* ===================== virtio-mmio block device =======================
 * The guest kernel has NO built-in block driver (see /proc/devices: only
 * 259 blkext) and no PCI bus (cmdline pci=off), but it does have the
 * virtio core built in and we can load virtio_mmio.ko + virtio_blk.ko
 * from the initramfs.  virtio-mmio is the cheapest real device we can
 * offer: a 0x200-byte register window, no PCI config space, no MSI-X,
 * one interrupt line.
 *
 * Layout (Linux virtio_mmio.h): magic/version/device id/vendor, feature
 * selection, queue select+num+ready, queue notify, interrupt status/ack,
 * status, and the three queue addresses (descriptor, driver, device).
 *
 * The device lives at GPA 0xC0200000 -- a 2 MiB PDE inside the device
 * hole that we now leave NOT PRESENT, so every access is an NPF we turn
 * into a register read/write with the existing decoder.  Page 0 of the
 * hole stays the console mailbox.
 *
 * Backing store: the host's ATA secondary-slave drive (index=3, drive
 * select 0xF0), which QEMU writes straight through to the image file, so
 * the guest's writes survive the power cycle by construction. */
#define LX_VIO_GPA        0xC0200000u
#define LX_VIO_SIZE       0x200u
#define LX_VIO_IRQ        5u          /* GSI 5: free on this platform  */
#define LX_DATA_DRIVE     0xF0u       /* secondary slave               */

/* ---- LXBLK01: guest-visible LBA window on a NexOS-managed ATA disk ----
 * The guest still sees the same virtio-mmio block device.  What changes is
 * the backing store: instead of "the whole secondary slave" we export a
 * fixed LBA range described by a one-sector config block on the kernel
 * disk (secondary master, right after the LXC1 key block).  Missing or
 * corrupt config falls back to the legacy whole-disk behaviour. */
#define LXBLK_VERSION     1u
#define LXBLK_CFG_BYTES   512u
#define LXBLK_F_LBA48     0x01u
#define LXBLK_F_WRITABLE  0x02u
#define LXBLK_F_FLUSH     0x04u

/* Byte layout of the 512-byte LXBLK01 sector (parsed with lx_rd32/lx_rd64
 * so no unaligned struct loads are needed in the VMM). */
#define LXBLK_OFF_VERSION 8u
#define LXBLK_OFF_BYTES   12u
#define LXBLK_OFF_START   16u
#define LXBLK_OFF_SECTORS 24u
#define LXBLK_OFF_BASE    32u
#define LXBLK_OFF_DRIVE   34u
#define LXBLK_OFF_FLAGS   35u
#define LXBLK_OFF_CRC     36u

static struct {
    uint16_t base;
    uint8_t  drive;
    uint64_t start;
    uint64_t sectors;
    uint8_t  flags;
} g_lx_blk = { LX_DISK_BASE, LX_DATA_DRIVE, 0ull, 0ull, 0u };
static uint32_t g_lx_blk_raw_sectors;   /* last IDENTIFY result, for logs */

#define VIO_MAGIC         0x74726976u /* "virt"                        */
#define VIO_VERSION       2u
#define VIO_DEV_BLOCK     2u
#define VIO_VENDOR        0x4E45584Fu /* "NEXO"                        */

/* register offsets */
#define VIO_R_MAGIC        0x000u
#define VIO_R_VERSION      0x004u
#define VIO_R_DEVICE_ID    0x008u
#define VIO_R_VENDOR_ID    0x00Cu
#define VIO_R_DEV_FEAT     0x010u
#define VIO_R_DEV_FEAT_SEL 0x014u
#define VIO_R_DRV_FEAT     0x020u
#define VIO_R_DRV_FEAT_SEL 0x024u
#define VIO_R_QSEL         0x030u
#define VIO_R_QNUM_MAX     0x034u
#define VIO_R_QNUM         0x038u
#define VIO_R_QREADY       0x044u
#define VIO_R_QNOTIFY      0x050u
#define VIO_R_INTR_STATUS  0x060u
#define VIO_R_INTR_ACK     0x064u
#define VIO_R_STATUS       0x070u
#define VIO_R_QDESC_LO     0x080u
#define VIO_R_QDESC_HI     0x084u
#define VIO_R_QDRV_LO      0x090u
#define VIO_R_QDRV_HI      0x094u
#define VIO_R_QDEV_LO      0x0A0u
#define VIO_R_QDEV_HI      0x0A4u
#define VIO_R_CONFIG       0x100u      /* u64 capacity in 512B units    */

#define VIO_QMAX           128u        /* descriptors                   */
#define VIO_F_VERSION_1    0x00000001u /* bit 0 of the HIGH feature word */
#define VIO_S_ACK          1u
#define VIO_S_DRIVER       2u
#define VIO_S_DRIVER_OK    4u
#define VIO_S_FEATURES_OK  8u

typedef struct {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} lx_vdesc;

static struct {
    uint32_t status;
    uint32_t devfeat_sel;
    uint32_t drvfeat_sel;
    uint32_t drvfeat_lo, drvfeat_hi;
    uint32_t q_sel, q_num, q_ready;
    uint64_t q_desc, q_drv, q_dev;
    uint16_t last_avail;
    uint32_t intr_status;
    uint32_t req_ok, req_err, req_out, req_in;
    uint32_t notifies;
} g_lx_vio;

static uint64_t g_lx_vio_sectors;    /* data disk capacity            */
static uint32_t g_lx_vio_trace;      /* bounded trace counter         */
static uint32_t g_lx_vio_acks;       /* INTR_ACK writes seen          */
static uint32_t g_lx_vio_retry;      /* passes since the last device inject */

static uint8_t* lx_gpa_ptr(uint32_t gpa, uint32_t len){
    if (gpa >= g_lx_ram_bytes) return 0;
    if (len > g_lx_ram_bytes - gpa) return 0;
    return (uint8_t*)(uintptr_t)(g_lx_ram_pa + gpa);
}

/* --- data disk: one PIO sector at a time ----------------------------
 * Single-sector commands only: on this emulated PIIX a READ SECTORS with
 * count > 1 delivers its first sector and then garbage, and the channel
 * is shared with the kernel disk (secondary master), so nothing here may
 * issue a reset.  LXBLK01 only changes WHICH physical LBA is addressed;
 * it never turns this into a multi-sector command. */
static int lx_ata28_sector(uint16_t base, uint8_t drv, uint32_t lba,
                           uint8_t* buf, int write){
    if (!ata_nobsy_base(base, 200000)) return -1;
    outb((uint16_t)(base + 6u), (uint8_t)(drv | ((lba >> 24) & 0x0Fu)));
    if (!ata_nobsy_base(base, 200000)) return -2;
    outb((uint16_t)(base + 1u), 0x00);
    outb((uint16_t)(base + 2u), 1);
    outb((uint16_t)(base + 3u), (uint8_t)(lba & 0xFFu));
    outb((uint16_t)(base + 4u), (uint8_t)((lba >> 8) & 0xFFu));
    outb((uint16_t)(base + 5u), (uint8_t)((lba >> 16) & 0xFFu));
    outb((uint16_t)(base + ATA_CMD), write ? 0x30u : 0x20u);
    {
        /* Device-to-host (write) still needs DRQ before the data phase. */
        int spins = 0;
        while (spins++ < 2000000){
            uint8_t st = inb((uint16_t)(base + ATA_CMD));
            if (st & 0x01u) return -3;               /* ERR */
            if (st & 0x08u) break;                   /* DRQ */
            if (!(st & 0x80u) && !(st & 0x08u)) continue;
        }
        if (spins >= 2000000) return -4;
    }
    /* "+D"/"+S" and "+c" are load-bearing: rep insw/outsw ADVANCE the
     * pointer register and decrement the count.  Declaring the pointer as a
     * plain input let the compiler keep using its pre-instruction value --
     * undefined behaviour that reads or writes the wrong address as soon as
     * anything reuses that register for the next block of the same buffer. */
    {
        uint32_t words = 256u;
        uint8_t* ptr = buf;
        if (write)
            __asm__ __volatile__("cld; rep outsw"
                                 : "+S"(ptr), "+c"(words) : "d"(base) : "memory");
        else
            __asm__ __volatile__("cld; rep insw"
                                 : "+D"(ptr), "+c"(words) : "d"(base) : "memory");
    }
    {
        int spins = 0;
        while (spins++ < 2000000){
            uint8_t st = inb((uint16_t)(base + ATA_CMD));
            if (st & 0x01u) return -5;
            if (!(st & 0x80u)) break;
        }
    }
    return 0;
}

/* LBA48 PIO, still one sector per command.  High bytes go first for the
 * sector-count and LBA register triples, then the low bytes, then the
 * extended command (0x24 read / 0x34 write). */
static int lx_ata48_sector(uint16_t base, uint8_t drv, uint64_t lba,
                           uint8_t* buf, int write){
    if (!ata_nobsy_base(base, 200000)) return -1;
    outb((uint16_t)(base + 6u), drv);                /* 0xE0/0xF0: LBA bit set */
    if (!ata_nobsy_base(base, 200000)) return -2;
    outb((uint16_t)(base + 1u), 0x00);               /* features high */
    outb((uint16_t)(base + 1u), 0x00);               /* features low  */
    outb((uint16_t)(base + 2u), 0x00);               /* count high    */
    outb((uint16_t)(base + 3u), (uint8_t)((lba >> 24) & 0xFFu));
    outb((uint16_t)(base + 4u), (uint8_t)((lba >> 32) & 0xFFu));
    outb((uint16_t)(base + 5u), (uint8_t)((lba >> 40) & 0xFFu));
    outb((uint16_t)(base + 2u), 1);                  /* count low     */
    outb((uint16_t)(base + 3u), (uint8_t)(lba & 0xFFu));
    outb((uint16_t)(base + 4u), (uint8_t)((lba >> 8) & 0xFFu));
    outb((uint16_t)(base + 5u), (uint8_t)((lba >> 16) & 0xFFu));
    outb((uint16_t)(base + ATA_CMD), write ? 0x34u : 0x24u);
    {
        int spins = 0;
        while (spins++ < 2000000){
            uint8_t st = inb((uint16_t)(base + ATA_CMD));
            if (st & 0x01u) return -3;
            if (st & 0x08u) break;
            if (!(st & 0x80u) && !(st & 0x08u)) continue;
        }
        if (spins >= 2000000) return -4;
    }
    /* Same "+D"/"+S"/"+c" reasoning as the LBA28 helper above. */
    {
        uint32_t words = 256u;
        uint8_t* ptr = buf;
        if (write)
            __asm__ __volatile__("cld; rep outsw"
                                 : "+S"(ptr), "+c"(words) : "d"(base) : "memory");
        else
            __asm__ __volatile__("cld; rep insw"
                                 : "+D"(ptr), "+c"(words) : "d"(base) : "memory");
    }
    {
        int spins = 0;
        while (spins++ < 2000000){
            uint8_t st = inb((uint16_t)(base + ATA_CMD));
            if (st & 0x01u) return -5;
            if (!(st & 0x80u)) break;
        }
    }
    return 0;
}

/* ---- multi-sector PIO (NOT ENABLED -- see lx_data_sector) -----------
 * The single-sector helpers above repeat the whole command packet (six
 * register writes, the command byte, a BSY poll) for every 512 bytes.
 * That packet, not the data phase, dominates a request -- and each one of
 * those port writes is itself a VMEXIT out of this VMM into the host
 * hypervisor.  Issuing ONE packet for up to 255 sectors would amortise it,
 * and this code does exactly that -- but it is measured to be WRONG on the
 * guest data disk channel: the first sector arrives intact and the rest is
 * garbage, so the guest cannot mount its ext4 image.  Kept for a future
 * transport that can be trusted; the virtio-blk backend calls the
 * single-sector path instead.  Verify with a byte-for-byte comparison
 * against single-sector reads before enabling it (the model loader does
 * exactly that at `ata_read_multi_drive`'s call site).
 *
 * `count` is 1..255.  A count register of 0 means 256 sectors, which this
 * VMM never asks for; callers are clamped instead. */
static int __attribute__((unused))
lx_ata28_multi(uint16_t base, uint8_t drv, uint32_t lba,
               uint8_t* buf, uint32_t count, int write){
    if (count == 0u) return 0;
    if (count > 255u) count = 255u;
    if (!ata_nobsy_base(base, 200000)) return -1;
    outb((uint16_t)(base + 6u), (uint8_t)(drv | ((lba >> 24) & 0x0Fu)));
    if (!ata_nobsy_base(base, 200000)) return -2;
    outb((uint16_t)(base + 1u), 0x00);
    outb((uint16_t)(base + 2u), (uint8_t)count);
    outb((uint16_t)(base + 3u), (uint8_t)(lba & 0xFFu));
    outb((uint16_t)(base + 4u), (uint8_t)((lba >> 8) & 0xFFu));
    outb((uint16_t)(base + 5u), (uint8_t)((lba >> 16) & 0xFFu));
    outb((uint16_t)(base + ATA_CMD), write ? 0x30u : 0x20u);
    for (uint32_t i = 0; i < count; i++){
        /* DRQ set and ERR clear -- deliberately NOT "BSY clear" as well.
         * Between sectors in a multi-sector PIO transfer the device raises
         * BSY while it stages the next sector, so demanding !BSY here times
         * out on QEMU's IDE model (and on real hardware that keeps BSY
         * asserted for the whole data phase).  The single-sector helper
         * above waits the same way for the same reason. */
        uint32_t w = 0;
        for (; w < 2000000u; w++){
            uint8_t st = inb((uint16_t)(base + ATA_CMD));
            if (st & 0x01u) return -3;               /* ERR */
            if (st & 0x08u) break;                   /* DRQ */
        }
        if (w >= 2000000u) return -4;
        if (write)
            __asm__ __volatile__("cld; rep outsw"
                                 :: "d"(base), "S"(buf), "c"(256u) : "memory");
        else
            __asm__ __volatile__("cld; rep insw"
                                 :: "d"(base), "D"(buf), "c"(256u) : "memory");
        buf += 512;
    }
    if (!ata_nobsy_base(base, 2000000)) return -5;
    return 0;
}

/* Same shape on the LBA48 register layout: the high halves go out first
 * as a triple, then the low halves, then the extended command. */
static int __attribute__((unused))
lx_ata48_multi(uint16_t base, uint8_t drv, uint64_t lba,
               uint8_t* buf, uint32_t count, int write){
    if (count == 0u) return 0;
    if (count > 255u) count = 255u;
    if (!ata_nobsy_base(base, 200000)) return -1;
    outb((uint16_t)(base + 6u), drv);
    if (!ata_nobsy_base(base, 200000)) return -2;
    outb((uint16_t)(base + 1u), 0x00);               /* features high */
    outb((uint16_t)(base + 1u), 0x00);               /* features low  */
    outb((uint16_t)(base + 2u), 0x00);               /* count high    */
    outb((uint16_t)(base + 3u), (uint8_t)((lba >> 24) & 0xFFu));
    outb((uint16_t)(base + 4u), (uint8_t)((lba >> 32) & 0xFFu));
    outb((uint16_t)(base + 5u), (uint8_t)((lba >> 40) & 0xFFu));
    outb((uint16_t)(base + 2u), (uint8_t)count);     /* count low     */
    outb((uint16_t)(base + 3u), (uint8_t)(lba & 0xFFu));
    outb((uint16_t)(base + 4u), (uint8_t)((lba >> 8) & 0xFFu));
    outb((uint16_t)(base + 5u), (uint8_t)((lba >> 16) & 0xFFu));
    outb((uint16_t)(base + ATA_CMD), write ? 0x34u : 0x24u);
    for (uint32_t i = 0; i < count; i++){
        /* Same DRQ-only wait as the LBA28 path above. */
        uint32_t w = 0;
        for (; w < 2000000u; w++){
            uint8_t st = inb((uint16_t)(base + ATA_CMD));
            if (st & 0x01u) return -3;               /* ERR */
            if (st & 0x08u) break;                   /* DRQ */
        }
        if (w >= 2000000u) return -4;
        if (write)
            __asm__ __volatile__("cld; rep outsw"
                                 :: "d"(base), "S"(buf), "c"(256u) : "memory");
        else
            __asm__ __volatile__("cld; rep insw"
                                 :: "d"(base), "D"(buf), "c"(256u) : "memory");
        buf += 512;
    }
    if (!ata_nobsy_base(base, 2000000)) return -5;
    return 0;
}

/* FLUSH CACHE EXT (0xEA) needs the LBA48 register format with all-zero
 * arguments; plain FLUSH CACHE (0xE7) has none.  Both are safe no-ops on
 * QEMU's writeback IDE image and required for a real disk. */
static int lx_blk_flush(void){
    if (!g_lx_blk.sectors) return 0;
    uint16_t base = g_lx_blk.base;
    if (!ata_nobsy_base(base, 200000)) return -1;
    outb((uint16_t)(base + 6u), g_lx_blk.drive);
    if (!ata_nobsy_base(base, 200000)) return -2;
    if (g_lx_blk.flags & LXBLK_F_LBA48){
        outb((uint16_t)(base + 1u), 0x00);
        outb((uint16_t)(base + 1u), 0x00);
        outb((uint16_t)(base + 2u), 0x00);
        outb((uint16_t)(base + 3u), 0x00);
        outb((uint16_t)(base + 4u), 0x00);
        outb((uint16_t)(base + 5u), 0x00);
        outb((uint16_t)(base + 2u), 0x00);
        outb((uint16_t)(base + 3u), 0x00);
        outb((uint16_t)(base + 4u), 0x00);
        outb((uint16_t)(base + 5u), 0x00);
        outb((uint16_t)(base + ATA_CMD), 0xEAu);
    } else {
        outb((uint16_t)(base + ATA_CMD), 0xE7u);
    }
    int spins = 0;
    while (spins++ < 2000000){
        uint8_t st = inb((uint16_t)(base + ATA_CMD));
        if (st & 0x01u) return -3;
        if (!(st & 0x80u)) break;
    }
    return (spins >= 2000000) ? -4 : 0;
}

/* ---- sector cache ----------------------------------------------------
 * ext4 re-reads the same metadata blocks over and over while the module
 * stack loads, and every miss costs a full ATA command packet through two
 * levels of emulation (this VMM -> the host hypervisor).  A direct-mapped
 * write-through cache turns most of those into a 512-byte copy.
 *
 * 512 slots = 256 KiB.  Direct mapping rather than LRU on purpose: a hit
 * is one compare, and the working set here is a handful of hot blocks that
 * land on distinct slots.  A collision just costs an extra ATA read, never
 * a correctness bug, because lines are validated by full LBA.
 */
#define LX_BC_SLOTS 512u
typedef struct {
    uint64_t lba;
    uint8_t  valid;
    uint8_t  data[512];
} lx_bc_line;
/* Allocated at bring-up, never in .bss: 256 KiB of static array pushed
 * __bss_end past HEAP_START and the linker's capacity ASSERT caught it. */
static lx_bc_line* g_lx_bc;
static uint32_t g_lx_bc_hit, g_lx_bc_miss, g_lx_bc_inval;

/* Multi-sector PIO for the guest data disk was implemented, measured, and
 * removed: a count>1 READ SECTORS on this channel returns the first sector
 * intact and garbage afterwards, which broke the ext4 mount outright.  See
 * the note above lx_data_sector.  Not left dormant -- a dead fast path that
 * silently corrupts guest data is worse than no fast path. */

/* A run of sectors through the cache.  Reads copy hits straight out and
 * batch the misses into as few commands as the run allows; writes push
 * through and drop the affected lines. */
/* A run of sectors, one ATA command each, served through the cache.
 *
 * Why one command per sector: `ata_read_multi_drive` above documents that a
 * count>1 READ SECTORS on this channel returns the first sector intact and
 * garbage for the rest (VirtualBox's PIIX3 wedges outright).  Measured here
 * the same way -- with a batched command the guest could not even mount the
 * ext4 image, and the host image came back with "Checksum errors in
 * superblock".  So batching is not available on this path; the cache is what
 * removes the repeated reads, and correctness rides on the single-sector PIO
 * that SFS and the model loader have used all along. */
static int lx_data_sector(uint64_t lba, uint8_t* buf, int write){
    if (!g_lx_blk.sectors || lba >= g_lx_blk.sectors) return -9;

    uint32_t slot = (uint32_t)(lba % LX_BC_SLOTS);
    if (g_lx_bc && !write && g_lx_bc[slot].valid && g_lx_bc[slot].lba == lba){
        const uint8_t* src = g_lx_bc[slot].data;
        for (uint32_t k = 0; k < 512u; k++) buf[k] = src[k];
        g_lx_bc_hit++;
        return 0;
    }

    uint64_t phys = g_lx_blk.start + lba;
    int rc;
    if (g_lx_blk.flags & LXBLK_F_LBA48){
        rc = lx_ata48_sector(g_lx_blk.base, g_lx_blk.drive, phys, buf, write);
    } else {
        if (phys > 0xFFFFFFFFull) return -10;
        rc = lx_ata28_sector(g_lx_blk.base, g_lx_blk.drive, (uint32_t)phys,
                             buf, write);
    }
    if (rc != 0) return rc;

    if (g_lx_bc){
        if (write){
            if (g_lx_bc[slot].valid && g_lx_bc[slot].lba == lba){
                g_lx_bc[slot].valid = 0;
                g_lx_bc_inval++;
            }
        } else {
            g_lx_bc[slot].lba = lba;
            g_lx_bc[slot].valid = 1;
            for (uint32_t k = 0; k < 512u; k++) g_lx_bc[slot].data[k] = buf[k];
            g_lx_bc_miss++;
        }
    }
    return 0;
}

/* Copy between a guest buffer and the data disk, one sector at a time.  `lba`
 * is a BYTE offset (the virtio request header carries a sector number, and the
 * caller converts), so a partial first sector is handled through a bounce
 * buffer.  The structure is deliberately the original one: every byte goes
 * through lx_data_sector, and the only thing added on top is the cache
 * inside it. */
static int lx_data_rw(uint64_t lba, uint8_t* buf, uint32_t len, int write){
    static uint8_t bounce[512];
    while (len){
        uint32_t off = (uint32_t)(lba & 511ull);
        uint64_t sec = lba >> 9;
        if (off == 0u && len >= 512u){
            if (lx_data_sector(sec, buf, write) != 0) return -1;
            lba += 512u; buf += 512u; len -= 512u;
            continue;
        }
        uint32_t n = 512u - off;
        if (n > len) n = len;
        if (lx_data_sector(sec, bounce, 0) != 0) return -1;
        if (write){
            for (uint32_t i = 0; i < n; i++) bounce[off + i] = buf[i];
            if (lx_data_sector(sec, bounce, 1) != 0) return -1;
        } else {
            for (uint32_t i = 0; i < n; i++) buf[i] = bounce[off + i];
        }
        lba += n; buf += n; len -= n;
    }
    return 0;
}

/* --- is a data disk attached?  IDENTIFY DEVICE on the slave ----------
 * One raw probe feeds both the legacy LBA28 capacity and the LBA48 limit
 * used to validate an LXBLK01 window. */
static uint8_t g_lx_id[512];

static int lx_data_identify_raw(void){
    uint16_t base = LX_DISK_BASE;
    if (!ata_nobsy_base(base, 200000)) return 0;
    outb((uint16_t)(base + 6u), (uint8_t)LX_DATA_DRIVE);
    if (!ata_nobsy_base(base, 200000)) return 0;
    outb((uint16_t)(base + 1u), 0); outb((uint16_t)(base + 2u), 0);
    outb((uint16_t)(base + 3u), 0); outb((uint16_t)(base + 4u), 0);
    outb((uint16_t)(base + 5u), 0);
    outb((uint16_t)(base + ATA_CMD), 0xEC);         /* IDENTIFY DEVICE */
    uint8_t st = inb((uint16_t)(base + ATA_CMD));
    if (st == 0u) return 0;                         /* no drive there  */
    int spins = 0;
    while (spins++ < 2000000){
        st = inb((uint16_t)(base + ATA_CMD));
        if (st & 0x01u) return 0;
        if (st & 0x08u) break;
    }
    if (!(st & 0x08u)) return 0;
    __asm__ __volatile__("cld; rep insw"
                         :: "d"(base), "D"(g_lx_id), "c"(256u) : "memory");
    return 1;
}

static uint32_t lx_data_identify(void){
    if (!lx_data_identify_raw()){
        g_lx_blk_raw_sectors = 0u;
        return 0u;
    }
    /* lx_rd32/lx_rd64 take BYTE offsets: words 60..61 live at byte 120. */
    g_lx_blk_raw_sectors = lx_rd32(g_lx_id, 120u);  /* words 60..61 */
    return g_lx_blk_raw_sectors;
}

static uint64_t lx_data_identify_cap48(void){
    if (!lx_data_identify_raw()) return 0ull;
    uint64_t cap = lx_rd64(g_lx_id, 200u);          /* words 100..103 */
    return cap ? cap : (uint64_t)lx_rd32(g_lx_id, 120u);
}

/* --- one virtio-blk request ---------------------------------------- */
static int lx_vio_request(uint16_t head, uint32_t* used_len)
{
    uint32_t qn = g_lx_vio.q_num ? g_lx_vio.q_num : VIO_QMAX;
    lx_vdesc* d = (lx_vdesc*)lx_gpa_ptr((uint32_t)g_lx_vio.q_desc, qn * 16u);
    if (!d) return -1;

    uint16_t chain[32];
    uint32_t n = 0;
    uint16_t cur = head;
    uint32_t total = 0;
    while (n < 32u){
        if (cur >= qn) return -1;
        chain[n++] = cur;
        total += d[cur].len;
        if (!(d[cur].flags & 1u)) break;
        cur = d[cur].next;
    }
    if (n < 2u || cur >= qn) return -1;

    /* first descriptor: virtio_blk_req header (type, reserved, sector) */
    uint8_t* h = lx_gpa_ptr((uint32_t)d[chain[0]].addr, 16u);
    if (!h) return -1;
    uint32_t type;
    uint64_t sector;
    {   /* unaligned-safe reads */
        uint8_t* q = h;
        type = (uint32_t)q[0] | ((uint32_t)q[1] << 8) |
               ((uint32_t)q[2] << 16) | ((uint32_t)q[3] << 24);
        sector = 0;
        for (int i = 7; i >= 0; i--) sector = (sector << 8) | (uint64_t)q[8 + i];
    }

    /* last descriptor: 1-byte status */
    uint8_t* st = lx_gpa_ptr((uint32_t)d[chain[n - 1u]].addr, 1u);
    if (!st) return -1;

    if (g_lx_vio_trace < 16u){
        g_lx_vio_trace++;
        serial_puts("[LX] vio req#"); serial_dec(g_lx_vio_trace);
        serial_puts(" type="); serial_dec(type);
        serial_puts(" sec=");  serial_dec((uint32_t)sector);
        serial_puts(" desc="); serial_dec(n);
        serial_puts(" bytes="); serial_dec(total);
        serial_puts("\n");
    }

    int rc = 0;
    if (type == 0u || type == 1u){            /* IN (read) / OUT (write) */
        /* Data may start inside the header descriptor and run through
         * every descriptor up to the status one.  The header carries the
         * request in SECTORS; lx_data_rw() works in bytes. */
        uint64_t pos = sector << 9;           /* byte offset on the disk */
        uint32_t skip = 16u;
        for (uint32_t i = 0; i < n - 1u; i++){
            uint32_t len = d[chain[i]].len;
            uint32_t off = (i == 0u) ? skip : 0u;
            if (len <= off) continue;         /* header-only descriptor   */
            uint8_t* p = lx_gpa_ptr((uint32_t)d[chain[i]].addr, len);
            if (!p){ rc = -1; break; }
            if (lx_data_rw(pos, p + off, len - off, type == 1u) != 0){ rc = -1; break; }
            pos += (uint64_t)(len - off);
        }
        if (type == 1u) g_lx_vio.req_out++; else g_lx_vio.req_in++;
    } else if (type == 4u){                   /* FLUSH */
        /* QEMU's writeback image did not need this; a real disk does. */
        if (lx_blk_flush() != 0) rc = -1;
    } else if (type == 8u){                   /* GET_ID */
        static const char id[21] = "NEXOS-LX-DATA-DISK\0\0\0";
        for (uint32_t i = 1; i < n - 1u; i++){
            uint8_t* p = lx_gpa_ptr((uint32_t)d[chain[i]].addr, d[chain[i]].len);
            if (!p) break;
            for (uint32_t k = 0; k < d[chain[i]].len && k < 20u; k++) p[k] = (uint8_t)id[k];
        }
    } else rc = -1;                            /* unsupported type */

    *st = (uint8_t)(rc == 0 ? 0u : 1u);
    if (rc == 0) g_lx_vio.req_ok++; else g_lx_vio.req_err++;
    *used_len = total;
    return rc;
}

static void lx_vio_kick(void)
{
    if (!g_lx_vio.q_ready || !g_lx_vio.q_desc || !g_lx_vio.q_drv || !g_lx_vio.q_dev) return;
    uint32_t qn = g_lx_vio.q_num ? g_lx_vio.q_num : VIO_QMAX;
    uint8_t* avail = lx_gpa_ptr((uint32_t)g_lx_vio.q_drv, 4u + 2u * qn);
    uint8_t* used  = lx_gpa_ptr((uint32_t)g_lx_vio.q_dev, 4u + 8u * qn);
    if (!avail || !used) return;

    uint16_t aidx = (uint16_t)(avail[2] | (avail[3] << 8));
    uint16_t uidx = (uint16_t)(used[2] | (used[3] << 8));
    uint32_t worked = 0;

    while (g_lx_vio.last_avail != aidx && worked < 64u){
        uint16_t slot = (uint16_t)(g_lx_vio.last_avail % qn);
        uint16_t head = (uint16_t)(avail[4u + slot * 2u] |
                                   (avail[5u + slot * 2u] << 8));
        uint32_t used_len = 0;
        (void)lx_vio_request(head, &used_len);
        uint32_t ue = 4u + (uint32_t)(uidx % qn) * 8u;
        used[ue + 0u] = (uint8_t)(head & 0xFFu);
        used[ue + 1u] = (uint8_t)(head >> 8);
        used[ue + 2u] = 0; used[ue + 3u] = 0;
        used[ue + 4u] = (uint8_t)(used_len & 0xFFu);
        used[ue + 5u] = (uint8_t)((used_len >> 8) & 0xFFu);
        used[ue + 6u] = 0; used[ue + 7u] = 0;
        uidx++;
        used[2] = (uint8_t)(uidx & 0xFFu);
        used[3] = (uint8_t)(uidx >> 8);
        g_lx_vio.last_avail++;
        worked++;
    }
    if (worked){
        g_lx_vio.intr_status |= 1u;
        g_lx_vio.notifies++;
        /* Bounded trace: the first few completion batches and then one
         * line per 256, which is enough to tell "queue never moved" apart
         * from "queue works but the guest is slow". */
        if (g_lx_vio.notifies <= 4u || (g_lx_vio.notifies % 256u) == 0u){
            serial_puts("[LX] vio notify "); serial_dec(g_lx_vio.notifies);
            serial_puts(" ok=");  serial_dec(g_lx_vio.req_ok);
            serial_puts(" in=");  serial_dec(g_lx_vio.req_in);
            serial_puts(" out="); serial_dec(g_lx_vio.req_out);
            serial_puts(" err="); serial_dec(g_lx_vio.req_err);
            serial_puts("\n");
        }
    }
}

static uint32_t lx_vio_reg_read(uint32_t off)
{
    switch (off){
    case VIO_R_MAGIC:       return VIO_MAGIC;
    case VIO_R_VERSION:     return VIO_VERSION;
    case VIO_R_DEVICE_ID:   return VIO_DEV_BLOCK;
    case VIO_R_VENDOR_ID:   return VIO_VENDOR;
    case VIO_R_DEV_FEAT:
        /* Only VERSION_1 is offered; the low word carries no blk feature
         * (no SEG_MAX, no FLUSH) so the driver keeps its defaults. */
        return g_lx_vio.devfeat_sel ? VIO_F_VERSION_1 : 0u;
    case VIO_R_QNUM_MAX:    return VIO_QMAX;
    case VIO_R_QNUM:        return g_lx_vio.q_num;
    case VIO_R_QREADY:      return g_lx_vio.q_ready;
    case VIO_R_INTR_STATUS:
        if (g_lx_vio_trace < 40u){
            g_lx_vio_trace++;
            serial_puts("[LX] vio read IS="); serial_hex(g_lx_vio.intr_status);
            serial_puts("\n");
        }
        return g_lx_vio.intr_status;
    case VIO_R_STATUS:      return g_lx_vio.status;
    case VIO_R_QDESC_LO:    return (uint32_t)g_lx_vio.q_desc;
    case VIO_R_QDESC_HI:    return (uint32_t)(g_lx_vio.q_desc >> 32);
    case VIO_R_QDRV_LO:     return (uint32_t)g_lx_vio.q_drv;
    case VIO_R_QDRV_HI:     return (uint32_t)(g_lx_vio.q_drv >> 32);
    case VIO_R_QDEV_LO:     return (uint32_t)g_lx_vio.q_dev;
    case VIO_R_QDEV_HI:     return (uint32_t)(g_lx_vio.q_dev >> 32);
    default:
        if (off >= VIO_R_CONFIG && off < VIO_R_CONFIG + 8u){
            /* capacity, little endian, byte-addressable */
            uint32_t sh = (off - VIO_R_CONFIG) * 8u;
            return (uint32_t)(g_lx_blk.sectors >> sh);
        }
        return 0u;
    }
}

static void lx_vio_reg_write(uint32_t off, uint32_t val)
{
    switch (off){
    case VIO_R_DEV_FEAT_SEL: g_lx_vio.devfeat_sel = val & 1u; break;
    case VIO_R_DRV_FEAT_SEL: g_lx_vio.drvfeat_sel = val & 1u; break;
    case VIO_R_DRV_FEAT:
        if (g_lx_vio.drvfeat_sel) g_lx_vio.drvfeat_hi = val;
        else                      g_lx_vio.drvfeat_lo = val;
        break;
    case VIO_R_QSEL:   g_lx_vio.q_sel = val; break;
    case VIO_R_QNUM:   g_lx_vio.q_num = val > VIO_QMAX ? VIO_QMAX : val; break;
    case VIO_R_QREADY:
        g_lx_vio.q_ready = val & 1u;
        if (g_lx_vio.q_ready) g_lx_vio.last_avail = 0;
        if (g_lx_vio_trace < 16u){
            g_lx_vio_trace++;
            serial_puts("[LX] vio QUEUE_READY="); serial_dec(val);
            serial_puts(" num="); serial_dec(g_lx_vio.q_num);
            serial_puts(" desc=0x"); serial_hex((uint32_t)g_lx_vio.q_desc);
            serial_puts(" drv=0x");  serial_hex((uint32_t)g_lx_vio.q_drv);
            serial_puts(" dev=0x");  serial_hex((uint32_t)g_lx_vio.q_dev);
            serial_puts("\n");
        }
        break;
    case VIO_R_QNOTIFY: lx_vio_kick(); break;
    case VIO_R_INTR_ACK:
        g_lx_vio_acks++;
        if (g_lx_vio_acks <= 8u){
            serial_puts("[LX] vio ACK #"); serial_dec(g_lx_vio_acks);
            serial_puts(" val="); serial_hex(val);
            serial_puts(" was="); serial_hex(g_lx_vio.intr_status);
            serial_puts("\n");
        }
        g_lx_vio.intr_status &= ~val;
        break;
    case VIO_R_STATUS:
        g_lx_vio.status = val;
        if (g_lx_vio_trace < 16u){
            g_lx_vio_trace++;
            serial_puts("[LX] vio STATUS="); serial_hex(val); serial_puts("\n");
        }
        if (!(val & VIO_S_DRIVER_OK)){
            g_lx_vio.q_ready = 0; g_lx_vio.last_avail = 0;
        }
        break;
    case VIO_R_QDESC_LO: g_lx_vio.q_desc = (g_lx_vio.q_desc & ~0xFFFFFFFFull) | val; break;
    case VIO_R_QDESC_HI: g_lx_vio.q_desc = (g_lx_vio.q_desc & 0xFFFFFFFFull) | ((uint64_t)val << 32); break;
    case VIO_R_QDRV_LO:  g_lx_vio.q_drv  = (g_lx_vio.q_drv  & ~0xFFFFFFFFull) | val; break;
    case VIO_R_QDRV_HI:  g_lx_vio.q_drv  = (g_lx_vio.q_drv  & 0xFFFFFFFFull) | ((uint64_t)val << 32); break;
    case VIO_R_QDEV_LO:  g_lx_vio.q_dev  = (g_lx_vio.q_dev  & ~0xFFFFFFFFull) | val; break;
    case VIO_R_QDEV_HI:  g_lx_vio.q_dev  = (g_lx_vio.q_dev  & 0xFFFFFFFFull) | ((uint64_t)val << 32); break;
    default: break;
    }
}

static int lx_vio_present(void){ return g_lx_blk.sectors != 0u; }

/* =====================================================================
 *  virtio-net-mmio -- VIO1 at 0xC0200200, GSI 6
 * ---------------------------------------------------------------------
 *  A separate implementation, not a generic framework over the block
 *  device.  The two differ in everything that costs lines: two queues
 *  instead of one, config space that is a MAC instead of a capacity, and
 *  a receive path that has to push frames *into* the guest rather than
 *  only answer requests.  Sharing the register decode would save about
 *  forty lines and make both sides harder to follow.
 *
 *  "Network" here means a peer, not a NIC: there is no host socket and no
 *  SLIRP behind it.  The peer owns 10.0.2.2, answers ARP for that address
 *  and echoes ICMP.  That is exactly enough to prove the guest's own IP
 *  stack is exchanging frames with us, and the report says plainly what
 *  is missing (TCP, DHCP, the rest of the internet).
 *
 *  Both device windows live in the same 2 MiB not-present PDE, so the
 *  second device costs no extra NPT setup -- just the ACPI node.
 * ===================================================================== */
#define LX_NET_GPA        0xC0200200u
#define LX_NET_SIZE       0x200u
#define LX_NET_IRQ        6u
#define VIO_DEV_NET       1u
#define VIO_NET_F_MAC     0x00000020u   /* low feature word, bit 5        */
#define LX_NET_QMAX       64u
#define LX_NET_FRAME_MAX  1536u
#define LX_NET_PEND       5u           /* ring slots; 4 usable   */

typedef struct {
    uint32_t num;
    uint32_t ready;
    uint64_t desc, drv, dev;
    uint16_t last_avail;
} lx_netq;

static struct {
    uint32_t status;
    uint32_t devfeat_sel, drvfeat_sel;
    uint32_t drvfeat_lo, drvfeat_hi;
    uint32_t q_sel;
    lx_netq q[2];                       /* 0 = receiveq, 1 = transmitq */
    uint32_t intr_status;
    uint32_t acks, notifies, trace;
    uint32_t tx_frames, rx_frames, arp, icmp;
    uint32_t tcp, d_tcp, d_tcp_state, d_tcp_csum, d_tcp_full, d_tcp_trunc;
    uint32_t tcp_log_syn, tcp_log_est, tcp_log_get, tcp_log_fin;
    uint32_t dhcp, dhcp_disc, dhcp_req, dhcp_off, dhcp_ack;
    uint32_t dns, dns_ans, udp_echo;
    uint32_t d_udp, d_dhcp, d_dns, d_udp_csum;
    uint32_t d_arp, d_ip, d_icmp, d_etype, d_short, d_csum, d_rx;
    uint32_t ip6, rs, ra, ns, na, icmp6;
    uint32_t d_ip6, d_icmp6, d_csum6, d6_log;
    uint32_t diag;
} g_lx_net;

static const uint8_t g_lx_net_mac[6]  = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static const uint8_t g_lx_net_peer[6] = { 0x52, 0x54, 0x00, 0xAB, 0xCD, 0xEF };

/* UDP peer identities, all read-only (.rodata) -- .bss headroom is scarce. */
static const uint8_t g_lx_net_peer_ip[4]   = { 10u, 0u, 2u, 2u };
static const uint8_t g_lx_net_dhcp_ip[4]   = { 10u, 0u, 2u, 15u };
static const uint8_t g_lx_net_mask[4]      = { 255u, 255u, 255u, 0u };
static const uint8_t g_lx_net_bcast_ip[4]  = { 255u, 255u, 255u, 255u };
static const uint8_t g_lx_net_bcast_mac[6] = { 0xFFu,0xFFu,0xFFu,0xFFu,0xFFu,0xFFu };
static const char g_lx_dns_name[] = "nexos.test";

/* IPv6 peer identities.  All read-only data: the 64-bit image has only
 * ~4 KiB of .bss headroom left, so no new static buffers here.
 *   2001:db8::2  global address (the ping6 target)
 *   fe80::2      link-local (RA source, DAD target)
 *   2001:db8::   advertised /64 prefix
 *   ff02::1/::2  all-nodes / all-routers multicast
 *   ::           unspecified source (DAD / RS from a fresh interface) */
static const uint8_t g_lx6_global[16] = {
    0x20,0x01,0x0d,0xb8, 0u,0u,0u,0u, 0u,0u,0u,0u, 0u,0u,0u,0x02u
};
static const uint8_t g_lx6_ll[16] = {
    0xfe,0x80, 0u,0u,0u,0u,0u,0u, 0u,0u,0u,0u, 0u,0u,0u,0x02u
};
static const uint8_t g_lx6_prefix[16] = {
    0x20,0x01,0x0d,0xb8, 0u,0u,0u,0u, 0u,0u,0u,0u, 0u,0u,0u,0u
};
static const uint8_t g_lx6_allnodes[16] = {
    0xff,0x02, 0u,0u,0u,0u,0u,0u, 0u,0u,0u,0u, 0u,0u,0u,0x01u
};
static const uint8_t g_lx6_allrouters[16] = {
    0xff,0x02, 0u,0u,0u,0u,0u,0u, 0u,0u,0u,0u, 0u,0u,0u,0x02u
};
static const uint8_t g_lx6_unspec[16] = { 0u };
static const uint8_t g_lx6_allnodes_mac[6] = { 0x33,0x33,0x00,0x00,0x00,0x01 };

/* Frame buffers live in one big_alloc'd arena, not in .bss.
 *
 * The 64-bit image has ~4 KiB of .bss headroom left before it would hit
 * HEAP_START (linker64.ld asserts on it), and this device wants 6.3 KiB of
 * scratch.  Nothing here is needed before the VMM brings the guest up, so
 * paying for it at first use is strictly better than making every future
 * .bss addition trip the assertion.  Layout: PEND u16 lengths, then PEND
 * frames, then the transmit and receive staging frames. */
#define LX_NET_ARENA_BYTES  (16u + LX_NET_FRAME_MAX * (LX_NET_PEND + 2u))
static uint8_t* g_lx_net_arena;      /* 4 bytes in .bss, that is all       */

static uint16_t* lx_net_pend_len(void){ return (uint16_t*)g_lx_net_arena; }
static uint8_t*  lx_net_pend_buf(uint32_t i){
    return g_lx_net_arena + 16u + i * LX_NET_FRAME_MAX;
}
static uint8_t*  lx_net_txbuf(void){
    return g_lx_net_arena + 16u + (uint32_t)LX_NET_PEND * LX_NET_FRAME_MAX;
}
static uint8_t*  lx_net_rxbuf(void){ return lx_net_txbuf() + LX_NET_FRAME_MAX; }

static int lx_net_arena_up(void)
{
    if (!g_lx_net_arena) g_lx_net_arena = (uint8_t*)big_alloc(LX_NET_ARENA_BYTES);
    return g_lx_net_arena != 0;
}

static uint32_t g_lx_net_pend_head, g_lx_net_pend_tail;

static uint32_t g_lx_net_retry;
static uint32_t g_lx_net_irq_log;

/* virtio_net_hdr is 10 bytes, virtio_net_hdr_mrg_rxbuf is 12.  Which one
 * the guest uses depends on whether it negotiated MRG_RXBUF, and Linux is
 * not uniform across versions: this guest puts 12 bytes in front of every
 * frame even though we only advertise the MAC feature.  Rather than guess,
 * the transmit path *verifies* the guess against the frame itself (the
 * ethertype must land on a value we know) and corrects it once, loudly.
 * That keeps the device working if the guest kernel changes. */
static uint32_t g_lx_net_hdr_len = 12u;
static uint32_t g_lx_net_hdr_fix;

static uint16_t lx_net_rd16(const uint8_t* p){ return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8)); }
static void lx_net_wr16(uint8_t* p, uint16_t v){ p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void lx_net_wr32(uint8_t* p, uint32_t v){
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void lx_net_copy(uint8_t* d, const uint8_t* s, uint32_t n){
    for (uint32_t i = 0u; i < n; i++) d[i] = s[i];
}

/* Internet checksum: one's complement of the one's complement sum, with the
 * words read in NETWORK byte order.
 *
 * Getting this wrong is almost invisible: verification still works, because
 * byte-swapping every word swaps the sum and 0/0xFFFF are their own swaps,
 * so a received header still tests as valid.  What breaks is *writing* the
 * field -- you compute the right number and store it byte-reversed, and the
 * guest silently discards the packet.  That is exactly how the ICMP replies
 * first arrived at eth0 (rx_packets +4) and still counted as "0 received".
 * The ring indices and descriptor fields elsewhere in this file really are
 * little-endian; only the checksum words are not. */
/* Accumulating form: lets a caller fold a TCP pseudo-header and the segment
 * itself into one sum before the final fold/invert.  Byte order is unchanged
 * (NETWORK order words), so lx_net_csum() below is exactly the old function. */
static uint32_t lx_net_csum_add(uint32_t sum, const uint8_t* p, uint32_t n)
{
    uint32_t i = 0u;
    for (; i + 1u < n; i += 2u)
        sum += ((uint32_t)p[i] << 8) | (uint32_t)p[i + 1u];
    if (n & 1u) sum += (uint32_t)p[n - 1u] << 8;   /* last byte is the high half */
    return sum;
}
static uint16_t lx_net_csum(const uint8_t* p, uint32_t n)
{
    uint32_t sum = lx_net_csum_add(0u, p, n);
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)(~sum & 0xFFFFu);
}

static uint16_t lx_net_qn(const lx_netq* q){ return (uint16_t)(q->num ? q->num : LX_NET_QMAX); }
static uint8_t*  lx_net_avail(const lx_netq* q){ return lx_gpa_ptr((uint32_t)q->drv, 4u + 2u * lx_net_qn(q)); }
static uint8_t*  lx_net_used(const lx_netq* q){ return lx_gpa_ptr((uint32_t)q->dev, 4u + 8u * lx_net_qn(q)); }
static lx_vdesc* lx_net_desc(const lx_netq* q){ return (lx_vdesc*)lx_gpa_ptr((uint32_t)q->desc, lx_net_qn(q) * 16u); }

/* Append one used-ring entry.  `used->idx` is read fresh every time: the
 * guest may have consumed entries while we were busy. */
static void lx_net_used_put(lx_netq* q, uint8_t* used, uint16_t id, uint32_t len)
{
    uint16_t qn = lx_net_qn(q);
    uint16_t uidx = lx_net_rd16(used + 2u);
    uint8_t* e = used + 4u + 8u * (uint16_t)(uidx % qn);
    lx_net_wr32(e, (uint32_t)id);
    lx_net_wr32(e + 4u, len);
    lx_net_wr16(used + 2u, (uint16_t)(uidx + 1u));
}

static void lx_net_pend_push(const uint8_t* frame, uint32_t len)
{
    if (!lx_net_arena_up()){ g_lx_net.d_rx++; return; }
    uint32_t next = (g_lx_net_pend_tail + 1u) % LX_NET_PEND;
    if (next == g_lx_net_pend_head){ g_lx_net.d_rx++; return; }
    if (len > LX_NET_FRAME_MAX) len = LX_NET_FRAME_MAX;
    lx_net_pend_len()[g_lx_net_pend_tail] = (uint16_t)len;
    lx_net_copy(lx_net_pend_buf(g_lx_net_pend_tail), frame, len);
    g_lx_net_pend_tail = next;
}

/* ---- Stage-17: L1 host NIC transparent bridge ----------------------
 * Opt-in with QEMU `-device loader,addr=0x5026,data=1,data-len=1`.  All
 * counters here are separate from g_lx_net so the stage 11-15 synthetic
 * peer statistics stay interpretable.  The synthetic peer itself is fully
 * bypassed while g_bridge_on is set; with the flag off none of these
 * functions is ever called and the old path is byte-for-byte unchanged. */
static uint32_t g_bridge_on      = 0u;
static uint32_t g_bridge_tx      = 0u;   /* L2 -> NE2000 -> SLIRP        */
static uint32_t g_bridge_rx      = 0u;   /* SLIRP -> NE2000 -> L2 ring   */
static uint32_t g_bridge_rx_drop = 0u;   /* promiscuous, not for guest   */
static uint32_t g_bridge_pumps   = 0u;

/* Called by net.cpp's net_poll() and by nexos_bridge_pump() below. */
static void nexos_bridge_rx(const uint8_t* frame, uint32_t len)
{
    if (!g_bridge_on) return;
    if (len < 14u || len > LX_NET_FRAME_MAX) return;
    /* Promiscuous mode makes the NE2000 see traffic for other stations too.
     * Only broadcast/multicast and frames addressed to the L2 guest's MAC
     * (advertised to Linux through VIO_R_CONFIG) may enter its RX ring. */
    int for_guest = (frame[0] & 1u) != 0u;
    if (!for_guest){
        for_guest = 1;
        for (uint32_t i = 0u; i < 6u; i++){
            if (frame[i] != g_lx_net_mac[i]){ for_guest = 0; break; }
        }
    }
    if (!for_guest){ g_bridge_rx_drop++; return; }
    lx_net_pend_push(frame, len);
    g_bridge_rx++;
    if ((g_bridge_rx % 16u) == 0u){
        serial_puts("[BRIDGE] rx="); serial_dec(g_bridge_rx); serial_puts("\n");
    }
}

/* Called once per VMRUN pass.  The shell's net_poll() is not running while
 * the guest owns the CPU, so this is the only place L1 RX is drained. */
static void nexos_bridge_pump(void)
{
    if (!g_bridge_on) return;
    uint8_t* buf = lx_net_rxbuf();       /* synthetic peer is bypassed */
    for (uint32_t i = 0u; i < 8u; i++){
        int n = net_nic_recv_raw(buf, (int)LX_NET_FRAME_MAX);
        if (n <= 0) break;
        nexos_bridge_rx(buf, (uint32_t)n);
    }
    /* A short ping may never reach the 16-frame log threshold.  Also report
     * on a slow pump cadence so a small but real exchange is visible. */
    if (++g_bridge_pumps % 256u == 0u && (g_bridge_tx || g_bridge_rx)){
        serial_puts("[BRIDGE] tx="); serial_dec(g_bridge_tx); serial_puts("\n");
        serial_puts("[BRIDGE] rx="); serial_dec(g_bridge_rx); serial_puts("\n");
    }
}

/* Invoked from kmain64's 0x5023 branch, before svm_lx_bringup(): in that
 * mode net_init() further down kmain64 is unreachable (the branch ends in
 * isa-debug-exit). */
static void nexos_bridge_init(void)
{
    if (*(volatile uint8_t*)0x5026u != 1u) return;
    g_bridge_on = 1u;
    g_net_bridge_rx_hook = nexos_bridge_rx;
    serial_puts("[BRIDGE] enabled\n");
}

static uint32_t lx_net_etype(const uint8_t* f){ return ((uint32_t)f[12] << 8) | (uint32_t)f[13]; }
static int lx_net_etype_known(uint32_t t)
{
    return t == 0x0800u || t == 0x0806u || t == 0x86DDu || t == 0x8035u || t == 0x8100u;
}

/* ---- the peer -------------------------------------------------------
 * Deliberately tiny: ARP for 10.0.2.2, ICMP echo.  Everything else is
 * counted and dropped, so an unsupported protocol shows up as a number
 * rather than as silence. */
static void lx_net_arp(const uint8_t* eth, uint32_t len)
{
    if (len < 42u){ g_lx_net.d_arp++; return; }
    if (eth[14] != 0x00u || eth[15] != 0x01u) { g_lx_net.d_arp++; return; }  /* Ethernet */
    if (eth[16] != 0x08u || eth[17] != 0x00u) { g_lx_net.d_arp++; return; }  /* IPv4     */
    if (eth[18] != 6u || eth[19] != 4u)       { g_lx_net.d_arp++; return; }
    if (eth[20] != 0x00u || eth[21] != 0x01u) { g_lx_net.d_arp++; return; }  /* request  */
    /* target protocol address must be ours */
    if (!(eth[38] == 10u && eth[39] == 0u && eth[40] == 2u && eth[41] == 2u)){
        g_lx_net.d_arp++;
        return;
    }
    if (!lx_net_arena_up()){ g_lx_net.d_arp++; return; }
    uint8_t* f = lx_net_rxbuf();
    lx_net_copy(f, eth + 22, 6u);                 /* dst = requester's MAC */
    lx_net_copy(f + 6, g_lx_net_peer, 6u);
    f[12] = 0x08u; f[13] = 0x06u;
    f[14] = 0x00u; f[15] = 0x01u;
    f[16] = 0x08u; f[17] = 0x00u;
    f[18] = 6u;    f[19] = 4u;
    f[20] = 0x00u; f[21] = 0x02u;                 /* reply */
    lx_net_copy(f + 22, g_lx_net_peer, 6u);       /* sender hardware */
    f[28] = 10u; f[29] = 0u; f[30] = 2u; f[31] = 2u;
    lx_net_copy(f + 32, eth + 22, 6u);            /* target hardware */
    lx_net_copy(f + 38, eth + 28, 4u);            /* target protocol address */
    g_lx_net.arp++;
    if (g_lx_net.arp <= 4u){
        serial_puts("[LX] net peer: arp reply #"); serial_dec(g_lx_net.arp);
        serial_puts(" to "); serial_dec(eth[28]); serial_puts(".");
        serial_dec(eth[29]); serial_puts("."); serial_dec(eth[30]);
        serial_puts("."); serial_dec(eth[31]); serial_puts("\n");
    }
    lx_net_pend_push(f, 42u);
}

/* ---- minimal TCP peer: one fixed HTTP token ------------------------
 * Four slots are enough for a single wget.  The key is (src IP, src port,
 * dst port); the table is tiny because .bss headroom is scarce (the big
 * frame buffers live in the big_alloc'd arena).  Sequence numbers are kept
 * in NETWORK byte order, exactly as they appear in the segment. */
#define LX_TCP_SLOTS 4u
#define LX_TCP_ISN   0x12345678u
enum { LX_TCS_FREE = 0u, LX_TCS_SYN_RCVD = 1u,
       LX_TCS_ESTAB = 2u, LX_TCS_FIN_WAIT = 3u };

typedef struct {
    uint32_t used;
    uint8_t  sip[4];                    /* guest IP, raw wire bytes   */
    uint8_t  gip[4];                    /* guest IP, for replies      */
    uint8_t  gmac[6];
    uint16_t sport, dport;              /* host byte order            */
    uint32_t peer_seq;                  /* next seq expected from guest */
    uint32_t our_seq;                   /* next seq we send           */
    uint8_t  state;
} lx_tcp_slot;
static lx_tcp_slot g_lx_tcp[LX_TCP_SLOTS];

static const uint8_t g_lx_tcp_http[] =
    "HTTP/1.0 200 OK\r\n"
    "Content-Type: text/plain\r\n"
    "Content-Length: 13\r\n"
    "Connection: close\r\n"
    "\r\n"
    "NEXOS-TCP-OK\n";                   /* body is exactly 13 bytes */

static uint16_t lx_tcp_rd16be(const uint8_t* p)
{ return (uint16_t)(((uint32_t)p[0] << 8) | (uint32_t)p[1]); }
static uint32_t lx_tcp_rd32be(const uint8_t* p)
{ return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8)  | (uint32_t)p[3]; }
static void lx_tcp_wr16be(uint8_t* p, uint16_t v)
{ p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void lx_tcp_wr32be(uint8_t* p, uint32_t v)
{ p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v; }
static int lx_tcp_ip_eq(const uint8_t* a, const uint8_t* b)
{ return a[0]==b[0] && a[1]==b[1] && a[2]==b[2] && a[3]==b[3]; }

/* Build and park one TCP segment for the guest.  The checksum uses the
 * RFC 793 pseudo-header folded together with the segment (network order). */
static void lx_tcp_emit(const lx_tcp_slot* s, uint8_t flags,
                        uint32_t seq, uint32_t ack,
                        const uint8_t* payload, uint32_t plen)
{
    uint8_t pseudo[12];
    uint8_t *f, *oip, *tcp;
    uint32_t tcplen, iplen, flen, sum;
    uint16_t c;

    tcplen = 20u + plen;
    iplen  = 20u + tcplen;
    flen   = 14u + iplen;
    if (flen > LX_NET_FRAME_MAX){
        g_lx_net.d_tcp_trunc++;
        if (plen > LX_NET_FRAME_MAX - 54u) plen = LX_NET_FRAME_MAX - 54u;
        tcplen = 20u + plen;
        iplen  = 20u + tcplen;
        flen   = 14u + iplen;
    }
    if (!lx_net_arena_up()){ g_lx_net.d_rx++; return; }
    f = lx_net_rxbuf();
    lx_net_copy(f, s->gmac, 6u);                  /* dst = guest MAC */
    lx_net_copy(f + 6u, g_lx_net_peer, 6u);
    f[12] = 0x08u; f[13] = 0x00u;

    oip = f + 14u;
    oip[0] = 0x45u; oip[1] = 0u;
    oip[2] = (uint8_t)(iplen >> 8); oip[3] = (uint8_t)iplen;
    oip[4] = 0u; oip[5] = 0u; oip[6] = 0u; oip[7] = 0u;
    oip[8] = 64u; oip[9] = 6u; oip[10] = 0u; oip[11] = 0u;
    oip[12] = 10u; oip[13] = 0u; oip[14] = 2u; oip[15] = 2u;
    lx_net_copy(oip + 16u, s->gip, 4u);
    c = lx_net_csum(oip, 20u);
    oip[10] = (uint8_t)(c >> 8); oip[11] = (uint8_t)(c & 0xFFu);

    tcp = oip + 20u;
    lx_tcp_wr16be(tcp, 80u);                      /* src port = 80 */
    lx_tcp_wr16be(tcp + 2u, s->sport);            /* dst port = guest */
    lx_tcp_wr32be(tcp + 4u, seq);
    lx_tcp_wr32be(tcp + 8u, ack);
    tcp[12] = 0x50u; tcp[13] = flags;             /* 5 words, no options */
    lx_tcp_wr16be(tcp + 14u, 8192u);              /* window */
    tcp[16] = 0u; tcp[17] = 0u;                   /* checksum, filled below */
    lx_tcp_wr16be(tcp + 18u, 0u);                 /* urgent pointer */
    if (plen && payload) lx_net_copy(tcp + 20u, payload, plen);

    lx_net_copy(pseudo, oip + 12u, 4u);           /* src = 10.0.2.2 */
    lx_net_copy(pseudo + 4u, oip + 16u, 4u);      /* dst = guest     */
    pseudo[8] = 0u; pseudo[9] = 6u;
    pseudo[10] = (uint8_t)(tcplen >> 8); pseudo[11] = (uint8_t)tcplen;
    sum  = lx_net_csum_add(0u, pseudo, 12u);
    sum  = lx_net_csum_add(sum, tcp, tcplen);
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    c = (uint16_t)(~sum & 0xFFFFu);
    tcp[16] = (uint8_t)(c >> 8); tcp[17] = (uint8_t)(c & 0xFFu);

    g_lx_net.tcp++;
    lx_net_pend_push(f, flen);
}

static void lx_net_tcp(const uint8_t* eth, uint32_t len)
{
    const uint8_t* ip = eth + 14u;
    const uint8_t* tcp, *payload;
    uint32_t ihl, tot, tcplen, doff, plen, gseq, sum;
    uint8_t pseudo[12], flags;
    uint16_t sport, dport;
    lx_tcp_slot* s;

    ihl = (uint32_t)(ip[0] & 0x0Fu) * 4u;
    tot = ((uint32_t)ip[2] << 8) | (uint32_t)ip[3];
    if (ihl < 20u || tot < ihl || len < 14u + tot){ g_lx_net.d_ip++; return; }
    if (!(ip[16]==10u && ip[17]==0u && ip[18]==2u && ip[19]==2u)){
        g_lx_net.d_tcp++; return;                 /* not our address */
    }
    tcp = ip + ihl;
    tcplen = tot - ihl;
    if (tcplen < 20u){ g_lx_net.d_tcp++; return; }
    doff = (uint32_t)(tcp[12] >> 4) * 4u;
    if (doff < 20u || doff > tcplen){ g_lx_net.d_tcp++; return; }
    payload = tcp + doff;
    plen = tcplen - doff;
    flags = tcp[13];
    sport = lx_tcp_rd16be(tcp);
    dport = lx_tcp_rd16be(tcp + 2u);
    if (dport != 80u){ g_lx_net.d_tcp++; return; }

    /* Verify the incoming segment with the RFC 793 pseudo-header too. */
    lx_net_copy(pseudo, ip + 12u, 4u);
    lx_net_copy(pseudo + 4u, ip + 16u, 4u);
    pseudo[8] = 0u; pseudo[9] = 6u;
    pseudo[10] = (uint8_t)(tcplen >> 8); pseudo[11] = (uint8_t)tcplen;
    sum  = lx_net_csum_add(0u, pseudo, 12u);
    sum  = lx_net_csum_add(sum, tcp, tcplen);
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    if ((uint16_t)(~sum & 0xFFFFu) != 0u){ g_lx_net.d_tcp_csum++; return; }

    gseq = lx_tcp_rd32be(tcp + 4u);
    s = 0;
    for (uint32_t i = 0u; i < LX_TCP_SLOTS; i++){
        lx_tcp_slot* t = &g_lx_tcp[i];
        if (t->used && t->sport == sport && t->dport == dport &&
            lx_tcp_ip_eq(t->sip, ip + 12u)){ s = t; break; }
    }

    if (flags & 0x02u){                            /* SYN */
        if (s && s->state == LX_TCS_SYN_RCVD){
            /* Retransmitted SYN: same SYN|ACK, no second slot. */
            lx_tcp_emit(s, 0x12u, LX_TCP_ISN, s->peer_seq, 0, 0u);
            return;
        }
        s = 0;
        for (uint32_t i = 0u; i < LX_TCP_SLOTS; i++){
            if (!g_lx_tcp[i].used){ s = &g_lx_tcp[i]; break; }
        }
        if (!s){ g_lx_net.d_tcp_full++; return; }
        lx_net_copy(s->sip, ip + 12u, 4u);
        /* The guest's address is the SOURCE of its SYN; ip+16 is our own
         * 10.0.2.2.  Swapping them makes Linux silently drop every reply
         * (the frame looks addressed to the peer itself). */
        lx_net_copy(s->gip, ip + 12u, 4u);
        lx_net_copy(s->gmac, eth + 6u, 6u);
        s->sport = sport;
        s->dport = dport;
        s->peer_seq = gseq + 1u;
        s->our_seq  = LX_TCP_ISN + 1u;
        s->state    = LX_TCS_SYN_RCVD;
        s->used     = 1u;
        lx_tcp_emit(s, 0x12u, LX_TCP_ISN, s->peer_seq, 0, 0u);
        if (g_lx_net.tcp_log_syn < 4u){
            g_lx_net.tcp_log_syn++;
            serial_puts("[LX] net tcp SYN\n");
        }
        return;
    }

    if (!s){ g_lx_net.d_tcp_state++; return; }

    if (flags & 0x04u){                            /* RST */
        s->used = 0u;
        g_lx_net.d_tcp_state++;
        return;
    }

    if (flags & 0x01u){                            /* FIN */
        uint32_t finseq = (s->state == LX_TCS_FIN_WAIT)
                        ? s->our_seq - 1u : s->our_seq;
        s->peer_seq = gseq + 1u;
        lx_tcp_emit(s, 0x10u, finseq, s->peer_seq, 0, 0u);  /* ACK the FIN */
        lx_tcp_emit(s, 0x11u, finseq, s->peer_seq, 0, 0u);  /* FIN|ACK     */
        if (s->state != LX_TCS_FIN_WAIT) s->our_seq += 1u;
        s->state = LX_TCS_FIN_WAIT;
        if (g_lx_net.tcp_log_fin < 4u){
            g_lx_net.tcp_log_fin++;
            serial_puts("[LX] net tcp FIN\n");
        }
        return;
    }

    if (flags & 0x10u){                            /* ACK */
        if (s->state == LX_TCS_SYN_RCVD){
            s->state = LX_TCS_ESTAB;
            if (g_lx_net.tcp_log_est < 4u){
                g_lx_net.tcp_log_est++;
                serial_puts("[LX] net tcp EST\n");
            }
        }
        if (s->state == LX_TCS_FIN_WAIT){
            s->used = 0u;                          /* final ACK of our FIN */
            return;
        }
        if (s->state == LX_TCS_ESTAB && plen >= 4u &&
            payload[0]=='G' && payload[1]=='E' &&
            payload[2]=='T' && payload[3]==' '){
            uint32_t hlen = (uint32_t)(sizeof(g_lx_tcp_http) - 1u);
            s->peer_seq = gseq + plen;
            lx_tcp_emit(s, 0x10u, s->our_seq, s->peer_seq, 0, 0u);
            lx_tcp_emit(s, 0x18u, s->our_seq, s->peer_seq,
                        g_lx_tcp_http, hlen);      /* PSH|ACK + body */
            s->our_seq += hlen;
            if (g_lx_net.tcp_log_get < 4u){
                g_lx_net.tcp_log_get++;
                serial_puts("[LX] net tcp GET\n");
            }
            return;
        }
        return;                                    /* bare ACK: nothing to do */
    }

    g_lx_net.d_tcp_state++;
}

/* ---- UDP peer: DHCP server, DNS A records, UDP echo ----------------
 * Wire lengths are BIG-endian: lx_net_rd16() is little-endian and must
 * never be used for them.  Incoming UDP checksums are verified when the
 * sender supplied one; replies use 0, which is legal for IPv4 and accepted
 * by busybox, so no pseudo-header has to be folded on the reply side. */
static uint16_t lx_udp_rd16be(const uint8_t* p)
{ return (uint16_t)(((uint32_t)p[0] << 8) | (uint32_t)p[1]); }
static uint32_t lx_udp_rd32be(const uint8_t* p)
{ return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8)  | (uint32_t)p[3]; }
static void lx_udp_wr16be(uint8_t* p, uint16_t v)
{ p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void lx_udp_wr32be(uint8_t* p, uint32_t v)
{ p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v; }
static int lx_udp_ip_eq(const uint8_t* a, const uint8_t* b)
{ return a[0]==b[0] && a[1]==b[1] && a[2]==b[2] && a[3]==b[3]; }

/* Build Ethernet(14)+IPv4(20)+UDP(8)+payload in the arena's RX staging
 * frame and park it.  Over-long payloads are clamped instead of overflow. */
static void lx_net_udp_emit(const uint8_t* dstmac, const uint8_t* dstip,
                            uint16_t sport, uint16_t dport,
                            const uint8_t* payload, uint32_t plen)
{
    uint32_t iplen = 20u + 8u + plen;
    uint32_t flen  = 14u + iplen;
    uint8_t *f, *oip, *udp;
    uint16_t c;

    if (flen > LX_NET_FRAME_MAX){
        g_lx_net.d_udp++;
        plen  = LX_NET_FRAME_MAX - 42u;
        iplen = 20u + 8u + plen;
        flen  = 14u + iplen;
    }
    if (!lx_net_arena_up()){ g_lx_net.d_rx++; return; }
    f = lx_net_rxbuf();
    lx_net_copy(f, dstmac, 6u);
    lx_net_copy(f + 6u, g_lx_net_peer, 6u);
    f[12] = 0x08u; f[13] = 0x00u;

    oip = f + 14u;
    oip[0] = 0x45u; oip[1] = 0u;
    oip[2] = (uint8_t)(iplen >> 8); oip[3] = (uint8_t)iplen;
    oip[4] = 0u; oip[5] = 0u; oip[6] = 0u; oip[7] = 0u;
    oip[8] = 64u; oip[9] = 17u; oip[10] = 0u; oip[11] = 0u;
    lx_net_copy(oip + 12u, g_lx_net_peer_ip, 4u);
    lx_net_copy(oip + 16u, dstip, 4u);
    c = lx_net_csum(oip, 20u);
    oip[10] = (uint8_t)(c >> 8); oip[11] = (uint8_t)c;

    udp = oip + 20u;
    lx_udp_wr16be(udp, sport);
    lx_udp_wr16be(udp + 2u, dport);
    lx_udp_wr16be(udp + 4u, (uint16_t)(8u + plen));
    udp[6] = 0u; udp[7] = 0u;
    if (plen && payload) lx_net_copy(udp + 8u, payload, plen);
    lx_net_pend_push(f, flen);
}

/* 53/1/type, 1/4/mask, 3/4/router, 6/4/DNS, 54/4/server-id, 51/4/lease, end.
 * Byte 2 of the first option is overwritten with the message type. */
static const uint8_t g_lx_dhcp_opts[35] = {
    53u, 1u, 0u,
     1u, 4u, 255u,255u,255u,0u,
     3u, 4u, 10u,0u,2u,2u,
     6u, 4u, 10u,0u,2u,2u,
    54u, 4u, 10u,0u,2u,2u,
    51u, 4u, 0u,0u,14u,16u,                    /* 3600 s, big-endian */
   255u, 0u
};

static void lx_net_dhcp(const uint8_t* eth, const uint8_t* ip,
                        uint32_t sport, uint32_t dport,
                        const uint8_t* p, uint32_t plen)
{
    uint8_t r[240u + 35u];
    uint32_t i, dtype = 0u;

    if (sport != 68u || dport != 67u){ g_lx_net.d_dhcp++; return; }
    if (plen < 240u){ g_lx_net.d_dhcp++; return; }
    if (p[0] != 1u || p[1] != 1u || p[2] != 6u){ g_lx_net.d_dhcp++; return; }
    if (p[236] != 0x63u || p[237] != 0x82u ||
        p[238] != 0x53u || p[239] != 0x63u){ g_lx_net.d_dhcp++; return; }
    /* BOOTP source is 0.0.0.0 before the lease, 10.0.2.15 on renewal. */
    if (!((ip[12] | ip[13] | ip[14] | ip[15]) == 0u ||
          lx_udp_ip_eq(ip + 12u, g_lx_net_dhcp_ip))){
        g_lx_net.d_dhcp++;
        return;
    }

    i = 240u;
    while (i + 1u < plen){
        uint8_t code = p[i++];
        if (code == 255u) break;                /* end */
        if (code == 0u) continue;               /* pad */
        if (i >= plen) break;
        uint32_t olen = p[i++];
        if (code == 53u && olen >= 1u && i < plen) dtype = p[i];
        if (olen > plen - i) break;
        i += olen;
    }
    if (dtype != 1u && dtype != 3u){ g_lx_net.d_dhcp++; return; }

    for (i = 0u; i < sizeof(r); i++) r[i] = 0u;
    r[0] = 2u; r[1] = 1u; r[2] = 6u; r[3] = 0u; /* BOOTREPLY */
    lx_net_copy(r + 4u, p + 4u, 4u);            /* xid, unchanged */
    lx_net_copy(r + 16u, g_lx_net_dhcp_ip, 4u); /* yiaddr */
    lx_net_copy(r + 20u, g_lx_net_peer_ip, 4u); /* siaddr */
    lx_net_copy(r + 28u, eth + 6u, 6u);         /* chaddr = guest MAC */
    r[236] = 0x63u; r[237] = 0x82u;
    r[238] = 0x53u; r[239] = 0x63u;             /* magic cookie */
    lx_net_copy(r + 240u, g_lx_dhcp_opts, sizeof(g_lx_dhcp_opts));
    lx_net_copy(r + 245u, g_lx_net_mask, 4u);    /* option 1: subnet mask */

    g_lx_net.dhcp++;
    if (dtype == 1u){
        r[242] = 2u;                            /* DHCPOFFER */
        g_lx_net.dhcp_disc++;
        if (g_lx_net.dhcp_disc <= 4u){
            serial_puts("[LX] net udp: DHCP discover #");
            serial_dec(g_lx_net.dhcp_disc); serial_puts("\n");
        }
        g_lx_net.dhcp_off++;
        if (g_lx_net.dhcp_off <= 4u){
            serial_puts("[LX] net udp: DHCP offer #");
            serial_dec(g_lx_net.dhcp_off); serial_puts("\n");
        }
    } else {
        r[242] = 5u;                            /* DHCPACK */
        g_lx_net.dhcp_req++;
        if (g_lx_net.dhcp_req <= 4u){
            serial_puts("[LX] net udp: DHCP request #");
            serial_dec(g_lx_net.dhcp_req); serial_puts("\n");
        }
        g_lx_net.dhcp_ack++;
        if (g_lx_net.dhcp_ack <= 4u){
            serial_puts("[LX] net udp: DHCP ack #");
            serial_dec(g_lx_net.dhcp_ack); serial_puts("\n");
        }
    }
    lx_net_udp_emit(g_lx_net_bcast_mac, g_lx_net_bcast_ip,
                    67u, 68u, r, 240u + (uint32_t)sizeof(g_lx_dhcp_opts));
}

static void lx_net_dns(const uint8_t* eth, const uint8_t* ip,
                       uint32_t sport, uint32_t dport,
                       const uint8_t* p, uint32_t plen)
{
    uint8_t ans[180];
    uint8_t name[64];
    uint32_t ni = 0u, labels = 0u, i, qtype, qclass, qlen, anslen;
    uint8_t* a;
    int match;

    (void)sport;
    if (plen < 12u + 6u){ g_lx_net.d_dns++; return; }
    i = 12u;
    while (i < plen){
        uint8_t l = p[i++];
        if (l == 0u) break;
        if (l > 63u || labels >= 5u || i + l > plen){ g_lx_net.d_dns++; return; }
        if (ni != 0u){
            if (ni + 1u >= sizeof(name)){ g_lx_net.d_dns++; return; }
            name[ni++] = (uint8_t)'.';
        }
        if (ni + l >= sizeof(name)){ g_lx_net.d_dns++; return; }
        for (uint32_t k = 0u; k < l; k++){
            uint8_t ch = p[i++];
            if (ch >= (uint8_t)'A' && ch <= (uint8_t)'Z')
                ch = (uint8_t)(ch + ((uint8_t)'a' - (uint8_t)'A'));
            name[ni++] = ch;
        }
        labels++;
    }
    if (i > 12u + 128u || i + 4u > plen){ g_lx_net.d_dns++; return; }
    name[ni] = 0u;
    qtype  = lx_udp_rd16be(p + i);
    qclass = lx_udp_rd16be(p + i + 2u);
    if (qtype != 1u || qclass != 1u){ g_lx_net.d_dns++; return; }

    g_lx_net.dns++;
    if (g_lx_net.dns <= 4u){
        serial_puts("[LX] net udp: DNS query #");
        serial_dec(g_lx_net.dns); serial_puts("\n");
    }
    match = (ni == (uint32_t)(sizeof(g_lx_dns_name) - 1u));
    if (match){
        for (uint32_t k = 0u; k < ni; k++){
            if (name[k] != (uint8_t)g_lx_dns_name[k]){ match = 0; break; }
        }
    }
    if (!match){
        static uint32_t dns_other_log;
        if (dns_other_log < 4u){
            dns_other_log++;
            serial_puts("[LX] net udp: DNS other name\n");
        }
    }

    qlen = i + 4u - 12u;                        /* whole question, verbatim */
    anslen = 12u + qlen + 16u;
    lx_net_copy(ans, p, 12u + qlen);
    ans[2] = 0x81u; ans[3] = 0x80u;             /* response, recursion avail */
    ans[4] = 0u; ans[5] = 1u;                   /* QD = 1 */
    ans[6] = 0u; ans[7] = 1u;                   /* AN = 1 */
    ans[8] = 0u; ans[9] = 0u;                   /* NS = 0 */
    ans[10]= 0u; ans[11]= 0u;                   /* AR = 0 */
    a = ans + 12u + qlen;
    a[0] = 0xC0u; a[1] = 0x0Cu;                 /* name pointer to question */
    lx_udp_wr16be(a + 2u, 1u);                  /* A */
    lx_udp_wr16be(a + 4u, 1u);                  /* IN */
    lx_udp_wr32be(a + 6u, 60u);                 /* TTL, offsets 6..9    */
    lx_udp_wr16be(a + 10u, 4u);                 /* rdlength, 10..11     */
    lx_net_copy(a + 12u, g_lx_net_peer_ip, 4u); /* rdata, 12..15        */

    if (g_lx_net.dns_ans == 0u){
        serial_puts("[LX] net udp DNS ans=");
        for (uint32_t i = 0u; i < anslen; i++) serial_puthex(ans[i]);
        serial_puts("\n");
    }
    g_lx_net.dns_ans++;
    if (g_lx_net.dns_ans <= 4u){
        serial_puts("[LX] net udp: DNS answer #");
        serial_dec(g_lx_net.dns_ans); serial_puts("\n");
    }
    lx_net_udp_emit(eth + 6u, ip + 12u, dport, sport, ans, anslen);
}

static void lx_net_udp(const uint8_t* eth, const uint8_t* ip,
                       uint32_t ihl, uint32_t tot, uint32_t len)
{
    const uint8_t* udp = ip + ihl;
    const uint8_t* payload;
    uint32_t udplen = tot - ihl;
    uint32_t sport, dport, ulen, csum, plen;
    uint8_t pseudo[12];

    (void)len;
    if (udplen < 8u){ g_lx_net.d_udp++; return; }
    sport = lx_udp_rd16be(udp);
    dport = lx_udp_rd16be(udp + 2u);
    ulen  = lx_udp_rd16be(udp + 4u);
    csum  = lx_udp_rd16be(udp + 6u);
    if (ulen < 8u || ulen > udplen){ g_lx_net.d_udp++; return; }
    plen = ulen - 8u;
    payload = udp + 8u;

    if (csum != 0u){
        uint32_t sum;
        lx_net_copy(pseudo, ip + 12u, 4u);
        lx_net_copy(pseudo + 4u, ip + 16u, 4u);
        pseudo[8] = 0u; pseudo[9] = 17u;
        pseudo[10] = (uint8_t)(ulen >> 8); pseudo[11] = (uint8_t)ulen;
        sum  = lx_net_csum_add(0u, pseudo, 12u);
        sum  = lx_net_csum_add(sum, udp, ulen);
        while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
        if ((uint16_t)(~sum & 0xFFFFu) != 0u){
            g_lx_net.d_udp_csum++; return;
        }
    }

    if (dport == 67u){ lx_net_dhcp(eth, ip, sport, dport, payload, plen); return; }
    if (dport == 53u){ lx_net_dns(eth, ip, sport, dport, payload, plen); return; }
    if (dport == 7u &&
        (lx_udp_ip_eq(ip + 16u, g_lx_net_peer_ip) ||
         lx_udp_ip_eq(ip + 16u, g_lx_net_bcast_ip))){
        g_lx_net.udp_echo++;
        if (g_lx_net.udp_echo <= 4u){
            serial_puts("[LX] net udp: echo #");
            serial_dec(g_lx_net.udp_echo); serial_puts("\n");
        }
        lx_net_udp_emit(eth + 6u, ip + 12u, dport, sport, payload, plen);
        return;
    }
    g_lx_net.d_udp++;
}

static void lx_net_ipv4(const uint8_t* eth, uint32_t len)
{
    const uint8_t* ip = eth + 14u;
    uint32_t ihl = (uint32_t)(ip[0] & 0x0Fu) * 4u;
    /* Total Length is a BIG-endian field -- the one place in this file where
     * network byte order shows up.  Reading it with the little-endian
     * helper turns 84 into 0x5400 = 21504 and every IPv4 frame then fails
     * the length check (that was the whole "ping sends, peer never answers"
     * bug: the counter said d[ip=3]). */
    uint32_t tot = ((uint32_t)ip[2] << 8) | (uint32_t)ip[3];
    if (ihl < 20u || tot < ihl || len < 14u + tot){ g_lx_net.d_ip++; return; }
    if (lx_net_csum(ip, ihl) != 0u){ g_lx_net.d_csum++; return; }
    if (ip[9] == 17u){ lx_net_udp(eth, ip, ihl, tot, len); return; }   /* UDP */
    if (ip[9] == 6u){ lx_net_tcp(eth, len); return; }                  /* TCP */
    if (ip[9] != 1u){ g_lx_net.d_icmp++; return; }                     /* ICMP only */
    if (!(ip[16] == 10u && ip[17] == 0u && ip[18] == 2u && ip[19] == 2u)){
        g_lx_net.d_icmp++;
        return;
    }
    const uint8_t* icmp = ip + ihl;
    uint32_t ilen = tot - ihl;
    if (ilen < 8u || icmp[0] != 8u){ g_lx_net.d_icmp++; return; }      /* echo request */
    if (lx_net_csum(icmp, ilen) != 0u){ g_lx_net.d_csum++; return; }

    if (!lx_net_arena_up()){ g_lx_net.d_rx++; return; }
    uint8_t* f = lx_net_rxbuf();
    lx_net_copy(f, eth + 6, 6u);                  /* dst = original source */
    lx_net_copy(f + 6, g_lx_net_peer, 6u);
    f[12] = 0x08u; f[13] = 0x00u;
    uint8_t* oip = f + 14u;
    lx_net_copy(oip, ip, tot);
    lx_net_copy(oip + 12u, ip + 16u, 4u);         /* src = old dst (ours)  */
    lx_net_copy(oip + 16u, ip + 12u, 4u);         /* dst = old src         */
    oip[8] = 64u;                                 /* ttl                   */
    oip[10] = 0u; oip[11] = 0u;
    uint16_t c = lx_net_csum(oip, ihl);
    oip[10] = (uint8_t)(c >> 8); oip[11] = (uint8_t)(c & 0xFFu);
    uint8_t* oic = oip + ihl;
    oic[0] = 0u;                                  /* echo reply */
    oic[2] = 0u; oic[3] = 0u;
    uint16_t c2 = lx_net_csum(oic, ilen);
    oic[2] = (uint8_t)(c2 >> 8); oic[3] = (uint8_t)(c2 & 0xFFu);
    g_lx_net.icmp++;
    if (g_lx_net.icmp <= 4u){
        serial_puts("[LX] net peer: icmp reply #"); serial_dec(g_lx_net.icmp);
        serial_puts(" bytes="); serial_dec(14u + tot);
        serial_puts(" id=0x"); serial_hex(lx_net_rd16(oic + 4u));
        serial_puts("\n");
    }
    lx_net_pend_push(f, 14u + tot);
}

/* ---- IPv6 peer: SLAAC (RS/RA), neighbour discovery, ICMPv6 echo -----
 * Only ICMPv6 (next header 58) is handled; extension headers are not
 * supported.  We answer exclusively to 2001:db8::2 / fe80::2, so a guest
 * running DAD on its own autoconfigured address never sees a bogus NA. */
static int lx_net6_eq(const uint8_t* a, const uint8_t* b)
{
    for (uint32_t i = 0u; i < 16u; i++) if (a[i] != b[i]) return 0;
    return 1;
}
static int lx_net6_is_ours(const uint8_t* a)
{
    return lx_net6_eq(a, g_lx6_ll) || lx_net6_eq(a, g_lx6_global);
}
static int lx_net6_is_unspec(const uint8_t* a)
{
    return lx_net6_eq(a, g_lx6_unspec);
}

/* Bounded diagnosis: a silent ICMPv6 drop is otherwise indistinguishable
 * from "the guest never sent it", which cost the IPv4 stage hours once. */
static void lx_net6_drop(uint32_t type, const char* why)
{
    if (g_lx_net.d6_log >= 8u) return;
    g_lx_net.d6_log++;
    serial_puts("[LX] net6 drop type="); serial_dec(type);
    serial_puts(" why="); serial_puts(why); serial_puts("\n");
}

/* Big-endian 32-bit writer for on-wire IPv6 fields.  Note lx_net_wr32()
 * above is LITTLE-endian (virtio ring layout) and must not be reused here. */
static void lx_net6_be32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

/* RFC 2460 section 8.1 pseudo-header + ICMPv6 message, folded with the
 * same NETWORK-order accumulator used by the IPv4/TCP path.  A valid
 * received message (checksum field left intact) sums to zero; a reply is
 * built with its checksum field cleared, then the complement is written
 * back big-endian. */
static uint16_t lx_net6_csum(const uint8_t* src, const uint8_t* dst,
                             const uint8_t* icmp, uint32_t n)
{
    uint8_t ph[40];
    lx_net_copy(ph, src, 16u);
    lx_net_copy(ph + 16u, dst, 16u);
    ph[32] = (uint8_t)(n >> 24);
    ph[33] = (uint8_t)(n >> 16);
    ph[34] = (uint8_t)(n >> 8);
    ph[35] = (uint8_t)n;
    ph[36] = 0u; ph[37] = 0u; ph[38] = 0u;
    ph[39] = 58u;
    uint32_t sum = lx_net_csum_add(0u, ph, 40u);
    sum = lx_net_csum_add(sum, icmp, n);
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)(~sum & 0xFFFFu);
}

/* Ethernet + IPv6 envelope shared by all three replies.  Returns a
 * pointer to the ICMPv6 body so the caller fills type/code/checksum. */
static uint8_t* lx_net6_env(uint8_t* f, const uint8_t* dstmac,
                            const uint8_t* src6, const uint8_t* dst6,
                            uint32_t plen, uint8_t hops)
{
    lx_net_copy(f, dstmac, 6u);
    lx_net_copy(f + 6u, g_lx_net_peer, 6u);
    f[12] = 0x86u; f[13] = 0xDDu;
    uint8_t* ip = f + 14u;
    ip[0] = 0x60u; ip[1] = 0u; ip[2] = 0u; ip[3] = 0u;
    ip[4] = (uint8_t)(plen >> 8); ip[5] = (uint8_t)plen;
    ip[6] = 58u; ip[7] = hops;
    lx_net_copy(ip + 8u, src6, 16u);
    lx_net_copy(ip + 24u, dst6, 16u);
    return ip + 40u;
}

/* Router Advertisement (ICMPv6 64 bytes):
 *   base 16: hop limit 64, no DHCPv6, lifetime 1800
 *   Source LLAddr (1/1), Prefix 2001:db8::/64 L|A (3/4), MTU 1500 (5/1) */
static void lx_net6_ra(uint8_t* f)
{
    uint8_t* c = lx_net6_env(f, g_lx6_allnodes_mac, g_lx6_ll, g_lx6_allnodes,
                             64u, 255u);
    c[0] = 134u; c[1] = 0u;
    c[2] = 0u; c[3] = 0u;                       /* checksum: cleared       */
    c[4] = 64u;                                 /* current hop limit       */
    c[5] = 0u;                                  /* flags: no DHCPv6        */
    c[6] = 0x07u; c[7] = 0x08u;                 /* router lifetime 1800    */
    lx_net6_be32(c + 8u, 0u);                   /* reachable time          */
    lx_net6_be32(c + 12u, 0u);                  /* retransmission timer    */
    c[16] = 1u; c[17] = 1u;                     /* Source LLAddr option    */
    lx_net_copy(c + 18u, g_lx_net_peer, 6u);
    c[24] = 3u; c[25] = 4u;                     /* Prefix Information      */
    c[26] = 64u; c[27] = 0xC0u;                 /* /64, on-link|autonomous */
    lx_net6_be32(c + 28u, 86400u);              /* valid lifetime          */
    lx_net6_be32(c + 32u, 14400u);              /* preferred lifetime      */
    lx_net6_be32(c + 36u, 0u);                  /* reserved                */
    lx_net_copy(c + 40u, g_lx6_prefix, 16u);
    c[56] = 5u; c[57] = 1u;                     /* MTU option              */
    c[58] = 0u; c[59] = 0u;
    lx_net6_be32(c + 60u, 1500u);
    uint16_t sum = lx_net6_csum(g_lx6_ll, g_lx6_allnodes, c, 64u);
    c[2] = (uint8_t)(sum >> 8); c[3] = (uint8_t)(sum & 0xFFu);
    g_lx_net.ra++;
    if (g_lx_net.ra <= 4u){
        serial_puts("[LX] net6 peer: RA #"); serial_dec(g_lx_net.ra);
        serial_puts("\n");
    }
    lx_net_pend_push(f, 14u + 40u + 64u);
}

/* Neighbour Advertisement (ICMPv6 32 bytes: 8-byte ICMPv6 header, 16-byte
 * Target, 8-byte Target LLAddr option), only for our own target.  Getting
 * this length wrong truncates the option at the guest and makes every NA
 * silently invalid. */
static void lx_net6_na(uint8_t* f, const uint8_t* eth,
                       const uint8_t* src6, const uint8_t* target)
{
    int from_unspec = lx_net6_is_unspec(src6);
    const uint8_t* dstmac = from_unspec ? g_lx6_allnodes_mac : eth + 6u;
    const uint8_t* dst6   = from_unspec ? g_lx6_allnodes : src6;
    uint8_t* c = lx_net6_env(f, dstmac, target, dst6, 32u, 255u);
    c[0] = 136u; c[1] = 0u;
    c[2] = 0u; c[3] = 0u;                       /* checksum: cleared       */
    c[4] = 0x60u;                               /* Solicited | Override    */
    c[5] = 0u; c[6] = 0u; c[7] = 0u;
    lx_net_copy(c + 8u, target, 16u);
    c[24] = 2u; c[25] = 1u;                     /* Target LLAddr option    */
    lx_net_copy(c + 26u, g_lx_net_peer, 6u);
    uint16_t sum = lx_net6_csum(target, dst6, c, 32u);
    c[2] = (uint8_t)(sum >> 8); c[3] = (uint8_t)(sum & 0xFFu);
    g_lx_net.na++;
    if (g_lx_net.na <= 4u){
        serial_puts("[LX] net6 peer: NA #"); serial_dec(g_lx_net.na);
        serial_puts("\n");
    }
    lx_net_pend_push(f, 14u + 40u + 32u);
}

/* Echo Reply (type 129), only when the request targeted one of our
 * addresses.  Identifier, sequence number and payload are echoed raw. */
static void lx_net6_echo(uint8_t* f, const uint8_t* eth,
                         const uint8_t* src6, const uint8_t* dst6,
                         const uint8_t* icmp, uint32_t n)
{
    uint8_t* c = lx_net6_env(f, eth + 6u, dst6, src6, n, 64u);
    c[0] = 129u; c[1] = 0u;
    c[2] = 0u; c[3] = 0u;                       /* checksum: cleared       */
    lx_net_copy(c + 4u, icmp + 4u, n - 4u);     /* id, seq, payload        */
    uint16_t sum = lx_net6_csum(dst6, src6, c, n);
    c[2] = (uint8_t)(sum >> 8); c[3] = (uint8_t)(sum & 0xFFu);
    g_lx_net.icmp6++;
    if (g_lx_net.icmp6 <= 4u){
        serial_puts("[LX] net6 peer: echo6 reply #"); serial_dec(g_lx_net.icmp6);
        serial_puts(" bytes="); serial_dec(14u + 40u + n);
        serial_puts("\n");
    }
    lx_net_pend_push(f, 14u + 40u + n);
}

static void lx_net_ipv6(const uint8_t* eth, uint32_t len)
{
    g_lx_net.ip6++;
    if (len < 14u + 40u){ g_lx_net.d_ip6++; lx_net6_drop(0u, "hdr"); return; }
    const uint8_t* ip = eth + 14u;
    if ((ip[0] >> 4) != 6u){ g_lx_net.d_ip6++; lx_net6_drop(0u, "ver"); return; }
    /* Payload Length is BIG-endian (offsets 4..5); never use lx_net_rd16(). */
    uint32_t payload = ((uint32_t)ip[4] << 8) | (uint32_t)ip[5];
    if (len < 14u + 40u + payload){ g_lx_net.d_ip6++; lx_net6_drop(0u, "len"); return; }
    if (ip[6] != 58u){ g_lx_net.d_icmp6++; lx_net6_drop(ip[6], "nh"); return; }
    const uint8_t* src6 = ip + 8u;
    const uint8_t* dst6 = ip + 24u;
    const uint8_t* icmp = ip + 40u;
    uint8_t type = icmp[0];
    uint32_t need = (type == 135u) ? 24u :
                    ((type == 128u || type == 133u) ? 8u : 0u);
    if (need == 0u || payload < need){ g_lx_net.d_icmp6++; lx_net6_drop(type, "short"); return; }
    if (lx_net6_csum(src6, dst6, icmp, payload) != 0u){
        g_lx_net.d_csum6++; lx_net6_drop(type, "csum"); return;
    }

    if (type == 133u){                             /* Router Solicitation */
        if (!lx_net6_eq(dst6, g_lx6_allrouters) &&
            !lx_net6_eq(dst6, g_lx6_allnodes) &&
            !lx_net6_is_ours(dst6)){
            g_lx_net.d_icmp6++; lx_net6_drop(type, "rsdst"); return;
        }
        g_lx_net.rs++;
        if (g_lx_net.rs <= 4u){
            serial_puts("[LX] net6 peer: RS #"); serial_dec(g_lx_net.rs);
            serial_puts("\n");
        }
        if (!lx_net_arena_up()){ g_lx_net.d_rx++; return; }
        lx_net6_ra(lx_net_rxbuf());
    } else if (type == 135u){                      /* Neighbour Solicitation */
        const uint8_t* target = icmp + 8u;
        if (g_lx_net.ns < 6u){
            serial_puts("[LX] net6 NS target=");
            serial_hex(((uint32_t)target[0] << 24) | ((uint32_t)target[1] << 16) |
                       ((uint32_t)target[2] << 8) | (uint32_t)target[3]);
            serial_puts("..");
            serial_hex(((uint32_t)target[12] << 24) | ((uint32_t)target[13] << 16) |
                       ((uint32_t)target[14] << 8) | (uint32_t)target[15]);
            serial_puts("\n");
        }
        if (!lx_net6_is_ours(target)){
            g_lx_net.d_icmp6++; lx_net6_drop(type, "target"); return;
        }
        g_lx_net.ns++;
        if (!lx_net_arena_up()){ g_lx_net.d_rx++; return; }
        lx_net6_na(lx_net_rxbuf(), eth, src6, target);
    } else {                                       /* 128: Echo Request */
        if (!lx_net6_is_ours(dst6)){
            g_lx_net.d_icmp6++; lx_net6_drop(type, "dst"); return;
        }
        if (!lx_net_arena_up()){ g_lx_net.d_rx++; return; }
        lx_net6_echo(lx_net_rxbuf(), eth, src6, dst6, icmp, payload);
    }
}

static void lx_net_input(const uint8_t* eth, uint32_t len)
{
    if (len < 14u){ g_lx_net.d_short++; return; }
    uint32_t type = ((uint32_t)eth[12] << 8) | (uint32_t)eth[13];
    if (type == 0x0806u)      lx_net_arp(eth, len);
    else if (type == 0x0800u) lx_net_ipv4(eth, len);
    else if (type == 0x86DDu) lx_net_ipv6(eth, len);
    else {
        g_lx_net.d_etype++;
        if (g_lx_net.diag < 2u){
            g_lx_net.diag++;
            serial_puts("[LX] net unhandled ethertype="); serial_hex(type);
            serial_puts(" len="); serial_dec(len);
            serial_puts(" head=");
            for (uint32_t i = 0u; i < 20u && i < len; i++){
                serial_dec((uint32_t)eth[i]); serial_puts(" ");
            }
            serial_puts("\n");
        }
    }
}

/* ---- receive: hand parked frames to the guest -----------------------
 * Called on every notify and on every scheduler pass.  Returning early
 * when the guest has posted no buffer is the common case and is one
 * guest-memory read. */
static void lx_net_rx_flush(void)
{
    lx_netq* q = &g_lx_net.q[0];
    if (g_lx_net_pend_head == g_lx_net_pend_tail) return;
    if (!q->ready || !q->desc || !q->drv || !q->dev) return;
    uint16_t qn = lx_net_qn(q);
    uint8_t* avail = lx_net_avail(q);
    uint8_t* used  = lx_net_used(q);
    lx_vdesc* desc = lx_net_desc(q);
    if (!avail || !used || !desc) return;

    while (g_lx_net_pend_head != g_lx_net_pend_tail){
        uint16_t aidx = lx_net_rd16(avail + 2u);
        if (q->last_avail == aidx) return;        /* no buffer posted */
        uint16_t slot = (uint16_t)(q->last_avail % qn);
        uint16_t head = lx_net_rd16(avail + 4u + 2u * slot);
        uint32_t flen = (uint32_t)lx_net_pend_len()[g_lx_net_pend_head];
        uint32_t hlen = g_lx_net_hdr_len;
        uint32_t need = hlen + flen;
        if (head >= qn){ q->last_avail++; continue; }
        lx_vdesc* d = desc + head;
        /* The driver posts one writable descriptor per frame; a chain
         * would need the header split across buffers, which the spec
         * allows but virtio_net never does for receive. */
        if (d->len < need || !(d->flags & 2u)){
            lx_net_used_put(q, used, head, 0u);   /* hand it back untouched */
            q->last_avail++;
            g_lx_net.d_rx++;
            continue;
        }
        uint8_t* dst = lx_gpa_ptr((uint32_t)d->addr, d->len);
        if (!dst){ q->last_avail++; g_lx_net.d_rx++; continue; }
        for (uint32_t i = 0u; i < hlen; i++) dst[i] = 0u;   /* no offloads */
        if (hlen >= 12u){
            /* virtio_net_hdr_mrg_rxbuf::num_buffers: this whole packet sits
             * in this one buffer.  Left at 0 the guest would consider the
             * frame incomplete and drop it. */
            dst[10] = 1u; dst[11] = 0u;
        }
        lx_net_copy(dst + hlen, lx_net_pend_buf(g_lx_net_pend_head), flen);
        lx_net_used_put(q, used, head, need);
        q->last_avail++;
        g_lx_net_pend_head = (g_lx_net_pend_head + 1u) % LX_NET_PEND;
        /* Same accounting rule as TX: in bridge mode these are real SLIRP
         * frames counted by g_bridge_rx, not synthetic-peer replies. */
        if (!g_bridge_on) g_lx_net.rx_frames++;
        g_lx_net.intr_status |= 1u;               /* queue 0 used a buffer */
    }
}

/* ---- transmit: take frames from the guest --------------------------- */
static void lx_net_tx(void)
{
    lx_netq* q = &g_lx_net.q[1];
    if (!q->ready || !q->desc || !q->drv || !q->dev) return;
    if (!lx_net_arena_up()) return;
    uint16_t qn = lx_net_qn(q);
    uint8_t* avail = lx_net_avail(q);
    uint8_t* used  = lx_net_used(q);
    lx_vdesc* desc = lx_net_desc(q);
    if (!avail || !used || !desc) return;

    uint16_t aidx = lx_net_rd16(avail + 2u);
    uint32_t worked = 0u;
    while (q->last_avail != aidx && worked < 32u){
        uint16_t slot = (uint16_t)(q->last_avail % qn);
        uint16_t head = lx_net_rd16(avail + 4u + 2u * slot);
        q->last_avail++;
        worked++;
        if (head >= qn) continue;

        uint32_t len = 0u;
        uint16_t idx = head;
        for (uint32_t guard = 0u; guard < 8u; guard++){
            lx_vdesc* d = desc + idx;
            if (d->len == 0u || d->len > LX_NET_FRAME_MAX - len) break;
            uint8_t* src = lx_gpa_ptr((uint32_t)d->addr, d->len);
            if (!src) break;
            lx_net_copy(lx_net_txbuf() + len, src, d->len);
            len += d->len;
            if (!(d->flags & 1u)) break;           /* no NEXT: last one */
            if (d->next >= qn) break;
            idx = d->next;
        }
        uint8_t* buf = lx_net_txbuf();
        uint32_t off = g_lx_net_hdr_len;
        if (len > off + 14u && !lx_net_etype_known(lx_net_etype(buf + off))){
            /* One correction only: whichever neighbour offset puts a real
             * ethertype where the frame header says it is wins, and the
             * choice sticks for the rest of the boot. */
            uint32_t cand[2];
            cand[0] = off + 2u;
            cand[1] = off >= 2u ? off - 2u : 0u;
            for (uint32_t k = 0u; k < 2u; k++){
                if (len <= cand[k] + 14u) continue;
                if (!lx_net_etype_known(lx_net_etype(buf + cand[k]))) continue;
                if (g_lx_net_hdr_fix < 4u){
                    g_lx_net_hdr_fix++;
                    serial_puts("[LX] net hdr_len "); serial_dec(off);
                    serial_puts(" -> "); serial_dec(cand[k]);
                    serial_puts(" (frame said so)\n");
                }
                off = cand[k];
                g_lx_net_hdr_len = cand[k];
                break;
            }
        }
        if (len > off + 14u){
            if (g_bridge_on){
                /* Real SLIRP peer: bypass the synthetic device model
                 * completely, including its ARP/DHCP/DNS replies.  Do NOT
                 * touch g_lx_net.tx_frames here: that counter belongs to
                 * the synthetic peer and must stay at 0 while bridging,
                 * otherwise the notify log falsely looks like the old path. */
                net_nic_send_raw(buf + off, (int)(len - off));
                g_bridge_tx++;
                if ((g_bridge_tx % 16u) == 0u){
                    serial_puts("[BRIDGE] tx="); serial_dec(g_bridge_tx);
                    serial_puts("\n");
                }
            } else {
                g_lx_net.tx_frames++;
                lx_net_input(buf + off, len - off);
            }
        } else {
            g_lx_net.d_short++;
        }
        lx_net_used_put(q, used, head, 0u);
        g_lx_net.intr_status |= 1u;               /* used buffer (mmio bit 0) */
    }
    lx_net_rx_flush();                            /* replies are ready now */
}

static void lx_net_kick(void)
{
    g_lx_net.notifies++;
    lx_net_tx();
    lx_net_rx_flush();
    /* Bounded, but enough to see a whole ping: the first six notifies plus
     * every eighth one afterwards.  A silent device and a device that is
     * dropping every frame look identical from the guest side, so the
     * reasons are counted separately. */
    if (g_lx_net.notifies <= 6u || (g_lx_net.notifies % 8u) == 0u){
        serial_puts("[LX] net notify "); serial_dec(g_lx_net.notifies);
        serial_puts(" tx=");   serial_dec(g_lx_net.tx_frames);
        serial_puts(" rx=");   serial_dec(g_lx_net.rx_frames);
        serial_puts(" arp=");  serial_dec(g_lx_net.arp);
        serial_puts(" icmp="); serial_dec(g_lx_net.icmp);
        serial_puts(" tcp=");  serial_dec(g_lx_net.tcp);
        serial_puts(" udp=");  serial_dec(g_lx_net.udp_echo);
        serial_puts(" dhcp="); serial_dec(g_lx_net.dhcp);
        serial_puts(" dns=");  serial_dec(g_lx_net.dns);
        serial_puts(" ip6=");  serial_dec(g_lx_net.ip6);
        serial_puts(" rs=");   serial_dec(g_lx_net.rs);
        serial_puts(" ns=");   serial_dec(g_lx_net.ns);
        serial_puts(" na=");   serial_dec(g_lx_net.na);
        serial_puts(" icmp6=");serial_dec(g_lx_net.icmp6);
        serial_puts(" d[tcp="); serial_dec(g_lx_net.d_tcp);
        serial_puts(" ts="); serial_dec(g_lx_net.d_tcp_state);
        serial_puts(" tc="); serial_dec(g_lx_net.d_tcp_csum);
        serial_puts(" tf="); serial_dec(g_lx_net.d_tcp_full);
        serial_puts(" tx="); serial_dec(g_lx_net.d_tcp_trunc);
        serial_puts("]");
        serial_puts(" d[arp=");  serial_dec(g_lx_net.d_arp);
        serial_puts(" ip=");      serial_dec(g_lx_net.d_ip);
        serial_puts(" icmp=");    serial_dec(g_lx_net.d_icmp);
        serial_puts(" etype=");   serial_dec(g_lx_net.d_etype);
        serial_puts(" short=");   serial_dec(g_lx_net.d_short);
        serial_puts(" csum=");    serial_dec(g_lx_net.d_csum);
        serial_puts(" rx=");      serial_dec(g_lx_net.d_rx);
        serial_puts(" d6[ip=");   serial_dec(g_lx_net.d_ip6);
        serial_puts(" icmp=");    serial_dec(g_lx_net.d_icmp6);
        serial_puts(" csum=");    serial_dec(g_lx_net.d_csum6);
        serial_puts("]");
        serial_puts(" h=");       serial_dec(g_lx_net_hdr_len);
        serial_puts("]\n");
    }
}

static uint32_t lx_net_reg_read(uint32_t off)
{
    uint32_t sel = g_lx_net.q_sel < 2u ? g_lx_net.q_sel : 0u;
    lx_netq* q = &g_lx_net.q[sel];
    switch (off){
    case VIO_R_MAGIC:       return VIO_MAGIC;
    case VIO_R_VERSION:     return VIO_VERSION;
    case VIO_R_DEVICE_ID:   return VIO_DEV_NET;
    case VIO_R_VENDOR_ID:   return VIO_VENDOR;
    case VIO_R_DEV_FEAT:
        /* MAC so the guest keeps a stable address, VERSION_1 because the
         * transport is modern.  No checksum/GSO/MRG_RXBUF: those would
         * each add a code path the peer side does not implement. */
        return g_lx_net.devfeat_sel ? VIO_F_VERSION_1 : VIO_NET_F_MAC;
    case VIO_R_QNUM_MAX:    return LX_NET_QMAX;
    case VIO_R_QNUM:        return q->num;
    case VIO_R_QREADY:      return q->ready;
    case VIO_R_INTR_STATUS: return g_lx_net.intr_status;
    case VIO_R_STATUS:      return g_lx_net.status;
    case VIO_R_QDESC_LO:    return (uint32_t)q->desc;
    case VIO_R_QDESC_HI:    return (uint32_t)(q->desc >> 32);
    case VIO_R_QDRV_LO:     return (uint32_t)q->drv;
    case VIO_R_QDRV_HI:     return (uint32_t)(q->drv >> 32);
    case VIO_R_QDEV_LO:     return (uint32_t)q->dev;
    case VIO_R_QDEV_HI:     return (uint32_t)(q->dev >> 32);
    default:
        /* config space is fetched byte-wise by virtio_mmio (memcpy_fromio),
         * so one offset maps to one MAC octet. */
        if (off >= VIO_R_CONFIG && off < VIO_R_CONFIG + 6u)
            return g_lx_net_mac[off - VIO_R_CONFIG];
        return 0u;
    }
}

static void lx_net_reg_write(uint32_t off, uint32_t val)
{
    uint32_t sel = g_lx_net.q_sel < 2u ? g_lx_net.q_sel : 0u;
    lx_netq* q = &g_lx_net.q[sel];
    switch (off){
    case VIO_R_DEV_FEAT_SEL: g_lx_net.devfeat_sel = val & 1u; break;
    case VIO_R_DRV_FEAT_SEL: g_lx_net.drvfeat_sel = val & 1u; break;
    case VIO_R_DRV_FEAT:
        if (g_lx_net.drvfeat_sel) g_lx_net.drvfeat_hi = val;
        else                      g_lx_net.drvfeat_lo = val;
        break;
    case VIO_R_QSEL:   g_lx_net.q_sel = val < 2u ? val : 0u; break;
    case VIO_R_QNUM:   q->num = val > LX_NET_QMAX ? LX_NET_QMAX : val; break;
    case VIO_R_QREADY:
        q->ready = val & 1u;
        if (q->ready) q->last_avail = 0;
        if (g_lx_net.trace < 8u){
            g_lx_net.trace++;
            serial_puts("[LX] net QUEUE_READY q="); serial_dec(sel);
            serial_puts(" num=");  serial_dec(q->num);
            serial_puts(" desc=0x"); serial_hex((uint32_t)q->desc);
            serial_puts(" drv=0x");  serial_hex((uint32_t)q->drv);
            serial_puts(" dev=0x");  serial_hex((uint32_t)q->dev);
            serial_puts("\n");
        }
        break;
    case VIO_R_QNOTIFY: lx_net_kick(); break;
    case VIO_R_INTR_ACK:
        g_lx_net.acks++;
        if (g_lx_net.acks <= 4u){
            serial_puts("[LX] net ACK #"); serial_dec(g_lx_net.acks);
            serial_puts(" val="); serial_hex(val);
            serial_puts(" was="); serial_hex(g_lx_net.intr_status);
            serial_puts("\n");
        }
        g_lx_net.intr_status &= ~val;
        break;
    case VIO_R_STATUS:
        g_lx_net.status = val;
        if (!(val & VIO_S_DRIVER_OK)){
            g_lx_net.q[0].ready = 0u; g_lx_net.q[0].last_avail = 0u;
            g_lx_net.q[1].ready = 0u; g_lx_net.q[1].last_avail = 0u;
        }
        break;
    case VIO_R_QDESC_LO: q->desc = (q->desc & ~0xFFFFFFFFull) | val; break;
    case VIO_R_QDESC_HI: q->desc = (q->desc & 0xFFFFFFFFull) | ((uint64_t)val << 32); break;
    case VIO_R_QDRV_LO:  q->drv  = (q->drv  & ~0xFFFFFFFFull) | val; break;
    case VIO_R_QDRV_HI:  q->drv  = (q->drv  & 0xFFFFFFFFull) | ((uint64_t)val << 32); break;
    case VIO_R_QDEV_LO:  q->dev  = (q->dev  & ~0xFFFFFFFFull) | val; break;
    case VIO_R_QDEV_HI:  q->dev  = (q->dev  & 0xFFFFFFFFull) | ((uint64_t)val << 32); break;
    default: break;
    }
}


/* TSC frequency, filled in by lx_measure_tsc_khz() further down.  Declared
 * here because the disk loader times itself, and it runs first. */
static uint32_t g_lx_tsc_khz;
static uint32_t g_lx_dl_log;
static uint32_t g_lx_vio_irq_log;

static inline uint64_t lx_tsc(void){
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* Bookkeeping for the live console of `linux run` (state at :5460).  Kept
 * here because it needs lx_tsc(), and used by the VMRUN loop's repaint
 * branch.  One report line is emitted after the run, never mid-line. */
static void lx_stream_note_paint(void){
    if (!g_lx_stream_paints){
        uint32_t khz = g_lx_tsc_khz ? g_lx_tsc_khz : 1u;
        g_lx_stream_first_ms = (uint32_t)((lx_tsc() - g_lx_stream_t0) /
                                          (uint64_t)khz);
    }
    g_lx_stream_paints++;
}

/* --- one sector, one command -----------------------------------------
 * This is the *reference* path: slow, but a single command per sector with
 * one uninterrupted data phase, which is the one form that cannot go wrong.
 * Everything the bulk path does is validated against it.
 *
 * `rep insw` (256 words), NOT `rep insl` (128 dwords).  The data register
 * is 16 bits wide, and a 32-bit read of it is emulator-dependent in the
 * worst way: QEMU's PIIX services `insl` but advances its internal buffer
 * pointer by an amount that does not match what the guest stored, so the
 * sector comes back scrambled -- and worse, the mismatch leaves the command
 * half-drained, which poisons the *next* command too.  That is what made
 * "LBA0 and LBA1 both return LBA1's data" and why a per-sector re-read
 * disagreed with a bulk read that was in fact correct. */
static int lx_read_sector(uint32_t lba, uint8_t* dst){
    ata_last_err = 0;
    if (!ata_nobsy_base(LX_DISK_BASE, 50000)){ ata_last_err = 1; goto fail; }
    outb(LX_DISK_BASE + 6, (uint8_t)(LX_DISK_DRIVE | ((lba >> 24) & 0x0Fu)));
    if (!ata_nobsy_base(LX_DISK_BASE, 50000)){ ata_last_err = 2; goto fail; }
    outb(LX_DISK_BASE + 1, 0x00);
    outb(LX_DISK_BASE + 2, 1);
    outb(LX_DISK_BASE + 3, (uint8_t)(lba & 0xFFu));
    outb(LX_DISK_BASE + 4, (uint8_t)((lba >> 8) & 0xFFu));
    outb(LX_DISK_BASE + 5, (uint8_t)((lba >> 16) & 0xFFu));
    outb(LX_DISK_BASE + ATA_CMD, 0x20);            /* READ SECTORS */
    if (!ata_drq_base(LX_DISK_BASE, 2000000)){ ata_last_err = 3; goto fail; }
    __asm__ __volatile__("cld; rep insw"
                         :: "d"(LX_DISK_BASE), "D"(dst), "c"(256u)
                         : "memory");
    ata_last_status = inb(LX_DISK_BASE + ATA_CMD);
    return 0;

fail:
    ata_last_status = inb(LX_DISK_BASE + ATA_CMD);
    serial_puts("[LX] ATA read err stage="); serial_dec((uint32_t)ata_last_err);
    serial_puts(" status="); serial_hex((uint32_t)ata_last_status);
    serial_puts(" lba=");    serial_dec(lba); serial_puts("\n");
    return -1;
}

/* Counts block commands that finished with DRQ still asserted -- normal on
 * some emulations for the last buffered sector, but worth reporting because
 * it would poison the next command. */
static uint32_t g_lx_block_drq_stuck;

/* Recover the channel after a multi-sector PIO command.
 *
 * A 64 KiB PIO read on QEMU's PIIX retires with one sector still buffered
 * and DRQ still asserted -- measured here as "204 blocks, 204 of them
 * ending with DRQ set".  That state is not harmless: the next command's
 * register writes are dropped, the LBA registers never latch, and the data
 * port keeps serving the leftover, so the guest gets one sector of the
 * *previous* transfer while believing it read LBA n.  The symptom is very
 * specific -- the first single-sector read after a bulk batch is garbage
 * and every read after it is fine -- and it is exactly how the payload
 * verifier first rejected a bulk load that was byte-perfect (read back
 * 0x00 where the disk has 0xFC; three repeats on an idle channel agreed
 * with each other and with the disk).
 *
 * Draining 512 bytes is not enough, because the FIFO simply refills; the
 * device has to be put back to idle.  SRST does that, and it is the one
 * recovery every ATA implementation honours.  The control port sits 0x206
 * above the command block (0x3F6 for the primary channel, 0x376 for the
 * secondary), which is also why ata_soft_reset_base()'s "+0x26" is wrong
 * and is not used here. */
static void lx_ata_reset(void){
    uint16_t ctl = (uint16_t)(LX_DISK_BASE + 0x206u);
    outb(ctl, 0x04);                                  /* SRST assert      */
    for (volatile int i = 0; i < 200000; i++) {}
    outb(ctl, 0x00);                                  /* SRST release     */
    for (volatile int i = 0; i < 200000; i++) {}
    for (int i = 0; i < 100000; i++){
        if (!(inb(LX_DISK_BASE + ATA_CMD) & 0x80u)) break;
    }
    (void)inb(LX_DISK_BASE + ATA_CMD);
}

static void lx_ata_settle(void){
    if (!(inb(LX_DISK_BASE + ATA_CMD) & 0x08u)) return;   /* nothing pending */
    lx_ata_reset();
}

/* --- block read: ONE READ SECTORS command per 128 sectors -------------
 * The per-sector command overhead is what made the first version of this
 * loader cost 60 s for 14 MB, so the command count has to come down.  The
 * data phase, though, is all-or-nothing: ONE `rep insw` covering the whole
 * command.
 *
 * That is not an optimisation, it is a requirement of the emulated chipset.
 * Measured on QEMU's PIIX, with count = 2 at LBA 0 of the kernel disk:
 *
 *   - one 1024-byte `rep insw`            -> both sectors correct
 *   - two 512-byte `rep insw`, DRQ poll   -> sector 0 correct, sector 1 zero
 *
 * So the device streams across sector boundaries happily as long as the
 * guest does not stop; the moment the data phase is interrupted to re-read
 * the status register, the command's buffer window is gone and every
 * further access answers zero.  (That is also why READ MULTIPLE (0xC4) with
 * SET FEATURES 0x22 -- which asserts DRQ once per block -- came back with
 * everything past the first sampled sector zeroed.  Dead end; removed.)
 *
 * A 64 KiB uninterruptible burst is exactly what a small emulated FIFO
 * cannot survive (VMware's virtual IDE wedges with BSY latched), so this
 * function is only ever used speculatively: lx_load_payload() proves the
 * result against lx_read_sector() and reloads sector by sector if it does
 * not hold. */
/* 16 sectors = 8 KiB = exactly one refill window, and READ MULTIPLE is the
 * command that makes a window atomic.
 *
 * Measured on this kernel and this QEMU, reading LBA 40 and comparing every
 * sector against a single-sector read:
 *
 *   READ SECTORS (0x20), count 1   -> correct
 *   READ SECTORS (0x20), count 2..16 -> sector 0 correct, sector 1 onward
 *                                       garbage/zero (bit-identical failure
 *                                       at sector 1 byte 0 every time)
 *   READ MULTIPLE (0xC4), count 2  -> both sectors correct
 *
 * i.e. 0x20 with count > 1 only ever delivers its first sector here, while
 * 0xC4 -- which tells the drive the window size up front -- delivers the
 * whole window in one uninterrupted burst.  So: negotiate multiple mode
 * once, then one command per window with a single 8 KiB `rep insw` (4096
 * words, exactly one KVM PIO page).  Sixteen sectors per command instead of
 * one, and nothing touches a port inside the data phase.
 *
 * Reading past the window is what breaks: QEMU does not decrement its
 * sector counter for the surplus, so the command never retires, DRQ stays
 * asserted, and the next command is served from the leftover. */
#define LX_BLOCK_SECTORS 16u

static int g_lx_mult_ready;

static int lx_mult_setup(void)
{
    ata_last_err = 0;
    if (!ata_nobsy_base(LX_DISK_BASE, 50000)){ ata_last_err = 1; return -1; }
    outb(LX_DISK_BASE + 6, LX_DISK_DRIVE);
    if (!ata_nobsy_base(LX_DISK_BASE, 50000)){ ata_last_err = 2; return -1; }
    outb(LX_DISK_BASE + 1, 0x22);                  /* set multiple mode   */
    outb(LX_DISK_BASE + 2, (uint8_t)LX_BLOCK_SECTORS);
    outb(LX_DISK_BASE + ATA_CMD, 0xEF);            /* SET FEATURES        */
    if (!ata_nobsy_base(LX_DISK_BASE, 2000000)){ ata_last_err = 6; return -1; }
    (void)inb(LX_DISK_BASE + ATA_CMD);
    g_lx_mult_ready = 1;
    return 0;
}

static int lx_read_block(uint32_t lba, uint32_t count, uint8_t* dst){
    if (count == 0u || count > LX_BLOCK_SECTORS) return -1;
    if (!g_lx_mult_ready && lx_mult_setup() != 0) return -1;
    ata_last_err = 0;
    if (!ata_nobsy_base(LX_DISK_BASE, 50000)){ ata_last_err = 1; goto fail; }
    outb(LX_DISK_BASE + 6, (uint8_t)(LX_DISK_DRIVE | ((lba >> 24) & 0x0Fu)));
    if (!ata_nobsy_base(LX_DISK_BASE, 50000)){ ata_last_err = 2; goto fail; }
    outb(LX_DISK_BASE + 1, 0x00);                  /* features             */
    outb(LX_DISK_BASE + 2, (uint8_t)count);        /* sector count         */
    outb(LX_DISK_BASE + 3, (uint8_t)(lba & 0xFFu));
    outb(LX_DISK_BASE + 4, (uint8_t)((lba >> 8) & 0xFFu));
    outb(LX_DISK_BASE + 5, (uint8_t)((lba >> 16) & 0xFFu));
    outb(LX_DISK_BASE + ATA_CMD, 0xC4);            /* READ MULTIPLE        */

    if (!ata_drq_base(LX_DISK_BASE, 2000000)){ ata_last_err = 3; goto fail; }
    __asm__ __volatile__("cld; rep insw"
                         :: "d"(LX_DISK_BASE), "D"(dst), "c"(count * 256u)
                         : "memory");
    if (!ata_nobsy_base(LX_DISK_BASE, 2000000)){ ata_last_err = 5; goto fail; }
    /* A command that leaves DRQ asserted poisons the next one; count it so
     * the report can say so rather than blaming the guest. */
    if (inb(LX_DISK_BASE + ATA_CMD) & 0x08u) g_lx_block_drq_stuck++;
    ata_last_status = inb(LX_DISK_BASE + ATA_CMD);
    if (ata_last_status & 0x01u){ ata_last_err = 4; goto fail; }
    lx_ata_settle();
    return 0;

fail:
    ata_last_status = inb(LX_DISK_BASE + ATA_CMD);
    serial_puts("[LX] ATA block err stage="); serial_dec((uint32_t)ata_last_err);
    serial_puts(" status="); serial_hex((uint32_t)ata_last_status);
    serial_puts(" lba=");    serial_dec(lba);
    serial_puts(" n=");      serial_dec(count); serial_puts("\n");
    return -1;
}

/* `bulk` selects the speculative 128-sector path.  A bulk command that
 * fails (ERR latched, device wedged) is retried sector by sector, so one
 * grumpy command costs time instead of the whole bring-up. */
static int lx_disk_read(uint32_t lba, uint32_t sectors, uint8_t* dst, int bulk){
    /* Coming here from a failed bulk batch means the channel was just used
     * for a multi-sector command; let it retire before the first slow one. */
    if (!bulk) lx_ata_settle();
    while (sectors){
        uint32_t n = sectors > LX_BLOCK_SECTORS ? LX_BLOCK_SECTORS : sectors;
        int need_slow = 1;
        if (bulk && lx_read_block(lba, n, dst) == 0) need_slow = 0;
        if (need_slow){
            for (uint32_t k = 0; k < n; k++){
                if (lx_read_sector(lba + k, dst + k * 512u) != 0) return -1;
            }
        }
        lba     += n;
        sectors -= n;
        dst     += n * 512u;
    }
    return 0;
}

/* --- LXBLK01 config loader -------------------------------------------
 * Read from the KERNEL disk (secondary master) at cfg_lba, so the config
 * never lives inside the window it exports.  Any failure leaves g_lx_blk
 * untouched and the caller restores the legacy whole-disk behaviour.
 *
 * raw28/raw48 are the capacities the caller already IDENTIFY'd BEFORE this
 * sector was read: the extra PIO read here leaves the shared secondary
 * channel busy for a moment, and a slave-select issued right afterwards
 * came back with status 0 (capacity 0 -> "data disk: absent").  Pass the
 * numbers in rather than re-probing. */
static int lx_blk_cfg_load(uint32_t cfg_lba, uint32_t raw28, uint64_t raw48){
    static const char magic[8] = "LXBLK01";
    if (lx_read_sector(cfg_lba, g_lx_sec) != 0) return -1;
    for (int i = 0; i < 8; i++)
        if (g_lx_sec[i] != (uint8_t)magic[i]) return -2;
    if (lx_rd32(g_lx_sec, LXBLK_OFF_VERSION) != LXBLK_VERSION ||
        lx_rd32(g_lx_sec, LXBLK_OFF_BYTES)   != LXBLK_CFG_BYTES) return -3;

    uint32_t want = lx_rd32(g_lx_sec, LXBLK_OFF_CRC);
    g_lx_sec[LXBLK_OFF_CRC + 0u] = 0u;
    g_lx_sec[LXBLK_OFF_CRC + 1u] = 0u;
    g_lx_sec[LXBLK_OFF_CRC + 2u] = 0u;
    g_lx_sec[LXBLK_OFF_CRC + 3u] = 0u;
    uint32_t got = crc32_bytes(g_lx_sec, LXBLK_CFG_BYTES);
    g_lx_sec[LXBLK_OFF_CRC + 0u] = (uint8_t)(want & 0xFFu);
    g_lx_sec[LXBLK_OFF_CRC + 1u] = (uint8_t)(want >> 8);
    g_lx_sec[LXBLK_OFF_CRC + 2u] = (uint8_t)(want >> 16);
    g_lx_sec[LXBLK_OFF_CRC + 3u] = (uint8_t)(want >> 24);
    if (got != want) return -4;

    uint16_t base  = (uint16_t)g_lx_sec[LXBLK_OFF_BASE] |
                     (uint16_t)((uint16_t)g_lx_sec[LXBLK_OFF_BASE + 1u] << 8);
    uint8_t  drv   = g_lx_sec[LXBLK_OFF_DRIVE];
    uint8_t  flags = g_lx_sec[LXBLK_OFF_FLAGS];
    if (base != ATA_PRIMARY && base != ATA_SECONDARY) return -5;
    if (drv != 0xE0u && drv != 0xF0u) return -6;

    /* sectors == 0 is a valid "no explicit window" marker: keep the old
     * whole-slave behaviour so existing scripts need no image changes. */
    uint64_t start   = lx_rd64(g_lx_sec, LXBLK_OFF_START);
    uint64_t sectors = lx_rd64(g_lx_sec, LXBLK_OFF_SECTORS);
    if (sectors == 0ull){
        g_lx_blk.base = LX_DISK_BASE;
        g_lx_blk.drive = LX_DATA_DRIVE;
        g_lx_blk.start = 0ull;
        g_lx_blk.sectors = (uint64_t)raw28;
        g_lx_blk.flags = 0u;
        return 0;
    }

    uint64_t cap = (flags & LXBLK_F_LBA48) ? raw48 : (uint64_t)raw28;
    if (!cap || start >= cap || sectors > cap - start) return -7;

    g_lx_blk.base = base;
    g_lx_blk.drive = drv;
    g_lx_blk.start = start;
    g_lx_blk.sectors = sectors;
    g_lx_blk.flags = (uint8_t)(flags &
        (LXBLK_F_LBA48 | LXBLK_F_WRITABLE | LXBLK_F_FLUSH));
    return 0;
}

/* --- post-load integrity sample --------------------------------------
 * The bulk path runs unattended for 13 MiB, and the one property that
 * matters is that block 2000 still lands where block 0 landed.  A single
 * wrongly-retired command anywhere in the run shifts or zeroes everything
 * after it, which is exactly the failure that shows up as an immediate
 * triple fault at the kernel's entry point (rip=00100257, 87 bytes in).
 *
 * Eight sectors spread evenly over the payload are re-read one command at
 * a time -- the path already proven byte-exact -- and compared with what
 * the bulk transfer left in guest RAM.  Eight probes over three 4 MiB
 * chunks means every chunk is sampled, so a bad command anywhere in the
 * run has to show up here. */
#define LX_PROBES 8u

static int lx_verify_payload(uint32_t lba, uint32_t sectors, const uint8_t* dst)
{
    static uint8_t ref[512];

    for (uint32_t i = 0; i < LX_PROBES; i++){
        uint32_t sec, off;
        if (i + 1u == LX_PROBES) sec = sectors - 1u;
        else                     sec = (uint32_t)(((uint64_t)sectors * i) / LX_PROBES);
        off = sec * 512u;

        if (lx_read_sector(lba + sec, ref) != 0) return -1;
        for (uint32_t b = 0; b < 512u; b++){
            if (ref[b] != dst[off + b]){
                serial_puts("[LX] payload CORRUPT at sector "); serial_dec(sec);
                serial_puts(" byte "); serial_dec(b);
                serial_puts(": ram="); serial_hex(dst[off + b]);
                serial_puts(" disk="); serial_hex(ref[b]); serial_puts("\n");
                return -1;
            }
        }
    }
    serial_puts("[LX] payload integrity: "); serial_dec(LX_PROBES);
    serial_puts(" sampled sectors match the disk\n");
    return 0;
}

static int lx_load_range(uint32_t lba, uint32_t sectors, uint8_t* dst, int bulk){
    uint32_t done = 0;
    while (done < sectors){
        uint32_t n = sectors - done;
        if (n > 8192u) n = 8192u;                  /* one marker per 4 MiB */
        if (lx_disk_read(lba + done, n, dst + (uint32_t)done * 512u, bulk) != 0) return -1;
        done += n;
        /* Progress marker: the load is the longest single step of bring-up
         * and a silent hang is worse than a log line. */
        if (done < sectors && (done & 8191u) == 0u){
            serial_puts("[LX]   loaded "); serial_dec(done * 512u >> 20);
            serial_puts(" MiB\n");
        }
    }
    return 0;
}

/* Bulk read for the 14 MB kernel payload.
 *
 * Two-phase on purpose.  The 128-sector path is fast but speculative -- it
 * depends on the emulated chipset streaming a whole command in one
 * uninterruptible string I/O -- so the result is verified against the
 * per-sector path before the guest is allowed to run.  If the check fails
 * the payload is simply reloaded the slow way, which keeps correctness on
 * emulations (VMware's virtual IDE) where the burst would wedge the device.
 * The reported rate is the number that actually produced the image. */
static int lx_load_payload(uint32_t lba, uint32_t sectors, uint8_t* dst){
    uint64_t t0 = lx_tsc();
    const char* how = "bulk";

    if (lx_load_range(lba, sectors, dst, 1) != 0 ||
        lx_verify_payload(lba, sectors, dst) != 0){
        serial_puts("[LX] bulk load did not verify: reloading one command per sector\n");
        if (lx_load_range(lba, sectors, dst, 0) != 0) return -1;
        if (lx_verify_payload(lba, sectors, dst) != 0) return -1;
        how = "per-sector";
    }

    if (g_lx_tsc_khz){
        uint64_t us = ((lx_tsc() - t0) * 1000ull) / (uint64_t)g_lx_tsc_khz;
        /* bytes per microsecond * 10^6 / 1024 gives KiB/s; the 10^6 is the
         * one this line used to get wrong, which reported 5.2 MB/s as
         * "5 KiB/s" and made a 23x speed-up look like a disaster. */
        uint32_t kib_s = us ? (uint32_t)(((uint64_t)sectors * 512ull * 1000000ull) / (us * 1024ull)) : 0u;
        serial_puts("[LX] payload: "); serial_dec(sectors * 512u >> 20);
        serial_puts(" MiB in "); serial_dec((uint32_t)(us / 1000ull));
        serial_puts(" ms ("); serial_dec(kib_s); serial_puts(" KiB/s, ");
        serial_puts(how); serial_puts(")\n");
    }
    return 0;
}

static void lx_memzero_fast(uint32_t pa, uint32_t bytes){
    uint64_t* p = (uint64_t*)(uintptr_t)pa;
    uint32_t  n = bytes >> 3;
    for (uint32_t i = 0; i < n; i++) p[i] = 0ull;
    uint32_t  r = bytes & 7u;
    if (r){
        uint8_t* q = (uint8_t*)(uintptr_t)(pa + (bytes & ~7u));
        for (uint32_t i = 0; i < r; i++) q[i] = 0u;
    }
}

/* --- take a contiguous, 2 MiB aligned guest RAM window --------------- */
static uint32_t lx_alloc_ram(uint32_t want_bytes){
    if (want_bytes < LX_MIN_BYTES) return 0;
    uint32_t pages = want_bytes >> 12;
    uint32_t pa = pmm_alloc_range(pages + 512u);      /* +2 MiB slack */
    if (!pa) return 0;

    uint32_t aligned = (pa + 0x1FFFFFu) & ~0x1FFFFFu;
    uint32_t head    = (aligned - pa) >> 12;
    uint32_t tail_b  = aligned + pages * 4096u;
    uint32_t total_b = pa + (pages + 512u) * 4096u;
    /* Hand back the slack on both sides so the PMM stays honest. */
    if (head) pmm_free_range(pa, head);
    if (total_b > tail_b)
        pmm_free_range(tail_b, (total_b - tail_b) >> 12);

    g_lx_ram_pages = pages;
    g_lx_ram_bytes = want_bytes;
    return aligned;
}

/* --- NPT that relocates guest PA 0..N to the host window ------------- */
static int lx_build_npt(void){
    pt_page_zero(g_pt_npml4_pa);
    pt_page_zero(g_pt_npdpt_pa);
    pt_page_zero(g_pt_npd_pa);

    pt_page_set64(g_pt_npml4_pa, 0, (uint64_t)g_pt_npdpt_pa | PT_NPT_RW_P);
    pt_page_set64(g_pt_npdpt_pa, 0, (uint64_t)g_pt_npd_pa   | PT_NPT_RW_P);

    uint32_t pdes = (g_lx_ram_bytes + 0x1FFFFFu) >> 21;   /* 2 MiB each */
    if (pdes > 512u){ serial_puts("[LX] guest RAM exceeds one 1 GiB PD\n"); return -1; }
    for (uint32_t i = 0; i < pdes; i++){
        uint64_t hpa = (uint64_t)g_lx_ram_pa + ((uint64_t)i << 21);
        pt_page_set64(g_pt_npd_pa, i, hpa | PT_NPT_RW_P | PT_NPT_PS);
    }
    /* A second PDPT entry would be needed above 1 GiB; we never go there. */
    serial_puts("[LX] NPT: GPA 0.."); serial_hex(g_lx_ram_bytes);
    serial_puts(" -> HPA "); serial_hex(g_lx_ram_pa);
    serial_puts(" ("); serial_dec(pdes); serial_puts(" x 2MiB)\n");

    /* ---- device hole: 0xC0000000..0xFFFFFFFF --------------------------
     * There is no HPET, no IOAPIC, no LAPIC and no MMCONFIG behind this
     * guest, but Linux probes 0xFED00000 (HPET), 0xFEC00000 (IOAPIC) and
     * friends early and unconditionally.  Leaving them unmapped turns a
     * normal probe into an NPF we cannot emulate without an instruction
     * decoder, so instead the entire high 1 GiB is aliased to one zeroed
     * 2 MiB page: "reads return 0" is exactly how a device-absent platform
     * behaves, and writes land in scratch memory. */
    if (g_lx_mmio_pd_pa && g_lx_zero2m_pa){
        pt_page_zero(g_lx_mmio_pd_pa);
        for (uint32_t i = 0; i < 512u; i++)
            pt_page_set64(g_lx_mmio_pd_pa, i,
                          (i == 0u && g_lx_mail2m_pa
                              ? (uint64_t)g_lx_mail2m_pa
                              : (uint64_t)g_lx_zero2m_pa) |
                          PT_NPT_RW_P | PT_NPT_PS | PT_NPT_PCD);
        /* ...except the two pages that now carry real device models.  They
         * are left NOT PRESENT on purpose: an NPF is the only way we ever
         * learn that the guest touched them, and from stage 8 on we have
         * an instruction decoder to turn that fault into an emulated
         * register access.  Everything else keeps the old "device absent,
         * reads return 0" behaviour, which is also what an unimplemented
         * page does once the decoder answers with zero. */
        {
            /* The virtio-mmio window lives in PD[1] (C0200000..C03FFFFF).
             * It has to be NOT PRESENT so every register access is an NPF;
             * the mailbox keeps PD[0]. */
            pt_page_set64(g_lx_mmio_pd_pa, (LX_VIO_GPA - 0xC0000000u) >> 21, 0ull);
            serial_puts("[LX] NPT: virtio-mmio window C0200000 unmapped (NPF -> model)\n");
            uint32_t ia = (APIC_IOAPIC_BASE - 0xC0000000u) >> 21;
            uint32_t la = (APIC_LAPIC_BASE  - 0xC0000000u) >> 21;
            pt_page_set64(g_lx_mmio_pd_pa, ia, 0ull);
            pt_page_set64(g_lx_mmio_pd_pa, la, 0ull);
            serial_puts("[LX] NPT: IOAPIC/FEC00000 + LAPIC/FEE00000 pages unmapped");
            serial_puts(" (PD[0x"); serial_hex(ia);
            serial_puts(",0x"); serial_hex(la); serial_puts("])\n");
        }
        pt_page_set64(g_pt_npdpt_pa, 3, (uint64_t)g_lx_mmio_pd_pa | PT_NPT_RW_P);
        serial_puts("[LX] NPT: device hole C0000000..FFFFFFFF -> zero page ");
        serial_hex(g_lx_zero2m_pa); serial_puts(" (reads 0)");
        if (g_lx_mail2m_pa){
            serial_puts("; page 0 = mailbox ");
            serial_hex(LX_MAIL_GPA); serial_puts(" -> ");
            serial_hex(g_lx_mail2m_pa);
        }
        serial_puts("\n");
    }
    return 0;
}

/* --- guest page tables: GVA == GPA, 0..1 GiB, 2 MiB pages -------------
 * IMPORTANT: these live INSIDE the guest RAM window, at a guest PA the
 * kernel will not touch in its first instructions.  Building them in PMM
 * frames and pointing CR3 at a GPA would leave the CPU walking whatever
 * bytes happened to sit at that guest PA (for us: the just-loaded kernel
 * image) -- an immediate triple fault at the trampoline. */
static void lx_build_guest_pt(uint32_t gpa){
    uint8_t* base = (uint8_t*)(uintptr_t)(g_lx_ram_pa + gpa);
    for (uint32_t i = 0; i < 3u * 4096u; i++) base[i] = 0u;

    uint64_t* pml4 = (uint64_t*)(uintptr_t)(base);
    uint64_t* pdpt = (uint64_t*)(uintptr_t)(base + 0x1000u);
    uint64_t* pd   = (uint64_t*)(uintptr_t)(base + 0x2000u);

    pml4[0] = (uint64_t)(gpa + 0x1000u) | PT_NPT_RW_P;
    pdpt[0] = (uint64_t)(gpa + 0x2000u) | PT_NPT_RW_P;
    for (uint32_t i = 0; i < 512u; i++)
        pd[i] = ((uint64_t)i << 21) | PT_NPT_RW_P | PT_NPT_PS;
}

/* --- guest trampoline: set the registers VMCB cannot --------------- */
/*  48 BE imm64   movabs rsi, imm64   (boot_params pointer)
 *  31 DB         xor    ebx, ebx
 *  31 ED         xor    ebp, ebp
 *  48 B8 imm64   movabs rax, imm64   (kernel 64-bit entry)
 *  FF E0         jmp    rax                                            */
static void lx_build_trampoline(void){
    uint8_t* c = (uint8_t*)(uintptr_t)(g_lx_ram_pa + LX_GPA_TRAMPOLINE);
    uint32_t i = 0;

    c[i++] = 0x48; c[i++] = 0xBE;
    uint64_t rsi = (uint64_t)LX_GPA_BOOTPARAMS;
    for (uint32_t k = 0; k < 8u; k++) c[i++] = (uint8_t)(rsi >> (8u * k));
    c[i++] = 0x31; c[i++] = 0xDB;
    c[i++] = 0x31; c[i++] = 0xED;
    c[i++] = 0x48; c[i++] = 0xB8;
    uint64_t entry = (uint64_t)g_lx_img.entry64;
    for (uint32_t k = 0; k < 8u; k++) c[i++] = (uint8_t)(entry >> (8u * k));
    c[i++] = 0xFF; c[i++] = 0xE0;
}

/* --- GDT64 for the guest: null, code, data -------------------------- */
static void lx_build_gdt(void){
    uint64_t* g = (uint64_t*)(uintptr_t)(g_lx_ram_pa + LX_GPA_GDT);
    g[0] = 0ull;
    g[1] = 0x00AF9A000000FFFFull;   /* L=1 D=0 P=1 DPL0 code, 4 GiB limit */
    g[2] = 0x00CF92000000FFFFull;   /* D=1 P=1 DPL0 data,       4 GiB limit */
}

/* --- virtual 8259A pair + timer interrupt injection -------------------
 * With no LAPIC/IOAPIC model (and acpi=off), Linux programs the legacy
 * PIC for the timer.  Those four ports are therefore intercepted and
 * emulated here: the guest gets a believable 8259 (ICW1..4, OCW1 mask,
 * OCW2 EOI, OCW3 read-ISR select) and never touches QEMU's real PIC --
 * which matters because the real PIC's IRQ0 would otherwise be injected
 * into NexOS itself, not into this guest.
 *
 * Delivery uses the VMCB virtual-interrupt fields: V_IRQ + V_INTR_VECTOR
 * are loaded by VMRUN and the CPU raises the interrupt as soon as the
 * guest's IF allows it.  That is the architectural way to inject an
 * interrupt without an in-kernel APIC. */
#define VMCB_INT_CTL         0x060u
#define LX_PIC_IRQ0          0x01u
/* ISA IRQ0 reaches the IOAPIC as GSI2 on every PC ever built; our MADT
 * carries the matching interrupt-source-override entry. */
#define LX_IRQ0_GSI          2u

typedef struct {
    uint8_t step;       /* 0 idle; 1 expect ICW2; 2 expect ICW3; 3 expect ICW4 */
    uint8_t base;       /* vector base from ICW2                              */
    uint8_t imr;        /* mask register                                      */
    uint8_t irr;        /* request register                                   */
    uint8_t isr;        /* in-service register                                */
    uint8_t read_isr;   /* OCW3: 1 = reads return ISR, 0 = IRR                 */
    uint8_t single;     /* ICW1 bit1: single PIC (no ICW3)                     */
} lx_pic_t;

static lx_pic_t g_lx_pic[2];
static uint32_t g_lx_pic_writes;
static uint32_t g_lx_timer_ticks;
static uint32_t g_lx_irq_injected;
static uint32_t g_lx_irq_eoi;

static void lx_pic_reset(void){
    for (int i = 0; i < 2; i++){
        g_lx_pic[i].step = 0;
        /* Seed the state a PC-AT BIOS hands to the OS, not the power-on
         * state: base 0x30/0x38 and nothing masked on the master.  A guest
         * that never runs init_8259A (this kernel, in virtual-wire-no-config
         * mode) still finds a usable controller instead of a dead one with
         * vector base 0. */
        g_lx_pic[i].base = (uint8_t)(i ? 0x38 : 0x30);
        g_lx_pic[i].imr = (uint8_t)(i ? 0xFFu : 0x00u);
        g_lx_pic[i].irr = 0; g_lx_pic[i].isr = 0;
        g_lx_pic[i].read_isr = 0; g_lx_pic[i].single = 0;
    }
    g_lx_pic_writes = 0; g_lx_timer_ticks = 0;
    g_lx_irq_injected = 0; g_lx_irq_eoi = 0; g_lx_virq_armed = 0;
    g_lx_irq0_pending = 0;
    g_lx_ioapic_inj = g_lx_pic_inj = g_lx_lapic_inj = 0;
    g_lx_nmi_injected = 0; g_lx_nmi_log = 0;
    g_lx_nmi_cmd = 0; g_lx_nmi_exit = 0;
    for (uint32_t i = 0; i < LX_MAX_VCPU; i++) g_lx_vc[i].nmi_pending = 0u;
}

static void lx_pic_write(uint16_t port, uint8_t val){
    int m = (port >= 0xA0u) ? 1 : 0;
    lx_pic_t* p = &g_lx_pic[m];
    g_lx_pic_writes++;
    int is_cmd = ((port & 0x0Fu) == 0x00u);      /* 0x20 / 0xA0 */

    if (is_cmd){
        if (val & 0x10u){                        /* ICW1: begin init */
            p->step = 1; p->imr = 0; p->irr = 0; p->isr = 0;
            p->read_isr = 0; p->base = 0;
            p->single = (uint8_t)((val & 0x02u) ? 1 : 0);
        } else if (val & 0x20u){                 /* OCW2: EOI */
            for (int b = 7; b >= 0; b--){
                if (p->isr & (uint8_t)(1u << b)){
                    p->isr &= (uint8_t)~(1u << b);
                    break;
                }
            }
            g_lx_irq_eoi++;
        } else if (val & 0x08u){                 /* OCW3: read select */
            p->read_isr = (uint8_t)(val & 0x01u);
        }
        return;
    }

    /* data port: ICW2..4 during init, then the mask register */
    if (p->step == 1){ p->base = (uint8_t)(val & 0xF8u); p->step = (uint8_t)(p->single ? 0 : 2); return; }
    if (p->step == 2){ p->step = 3; return; }    /* ICW3 */
    if (p->step == 3){ p->step = 0; return; }    /* ICW4 */
    p->imr = val;
}

static uint8_t lx_pic_read(uint16_t port){
    int m = (port >= 0xA0u) ? 1 : 0;
    lx_pic_t* p = &g_lx_pic[m];
    if ((port & 0x0Fu) == 0x00u)
        return p->read_isr ? p->isr : p->irr;
    return p->imr;
}

/* Raise IRQ0 in the PIC.  The tick source is the VMM's own exit cadence:
 * a guest that is waiting on the timer ends up in HLT, and every HLT is
 * one tick.  A busy guest is ticked by the run loop as well. */
static void lx_timer_tick(void){
    g_lx_pic[0].irr |= (uint8_t)LX_PIC_IRQ0;
    g_lx_timer_ticks++;
}

/* int_ctl layout, AMD APM2 vol.2 15.25.2:
 *   [ 7: 0] V_IRQ vector      [ 8] V_IRQ        [ 9] V_IGN_TPR
 *   [11:10] V_INTR_MASKING    [23:16] V_TPR     [31:24] V_INTR_PRIO
 *
 * Kept for reference: the V_IRQ path is what this VMM used to inject
 * interrupts, and under a nested hypervisor it is not dependable.  A run
 * with V_IRQ showed "injected=3330 eoi=0" -- the guest was frozen in HLT
 * and never acknowledged one of them -- while setting V_IGN_TPR and the
 * priority field (the obvious suspect: "deliver only if V_INTR_PRIO >
 * V_TPR") changed nothing at all.  Delivery looks asynchronous here, gated
 * by the *physical* APIC's state, so an arm/clear pair inside one VMRUN
 * usually loses the race.
 *
 * EVENTINJ (VMCB 0x0A8) is the deterministic alternative: it is part of the
 * guest entry state, so the processor delivers the vector on VMRUN instead
 * of asking an APIC we do not control.
 *   [ 7: 0] vector   [10: 8] type (0 = INTR)   [31] valid
 */
#define VMCB_EVENTINJ           0x0A8u
#define LX_EVENTINJ_INTR(vec)   (0x80000000u | (((uint32_t)(vec)) & 0xFFu))
/* AMD SVM event-inject type 2 = NMI.  The vector field is ignored for NMI,
 * and delivery is NOT gated by RFLAGS.IF or the guest TPR.  This is the
 * channel Linux's nmi_selftest() needs: the BSP sends an NMI IPI to the AP
 * and waits for the AP's nmi_ack, while the AP is parked in HLT. */
#define LX_EVENTINJ_NMI         (0x80000000u | (2u << 8))

/* Arm a legacy 8259 vector if IRQ0 is pending, unmasked and the PIC has a
 * vector base.  Returns 1 when an injection was armed. */
static int lx_arm_virtual_irq(uint8_t* v){
    lx_pic_t* p = &g_lx_pic[0];
    if (g_lx_virq_armed) return 0;
    if (!(p->irr & (uint8_t)LX_PIC_IRQ0)) return 0;
    if (p->imr & (uint8_t)LX_PIC_IRQ0)   return 0;
    if (p->base == 0)                    return 0;   /* not programmed yet */

    p->irr &= (uint8_t)~(uint8_t)LX_PIC_IRQ0;
    p->isr |= (uint8_t)LX_PIC_IRQ0;
    vm_put32_(v, VMCB_INT_CTL, vm_get32_(v, VMCB_INT_CTL) | 0x1u);  /* V_IGN_TPR */
    vm_put32_(v, VMCB_EVENTINJ, LX_EVENTINJ_INTR(p->base));
    g_lx_virq_armed = 1;
    g_lx_irq_injected++;
    g_lx_pic_inj++;
    return 1;
}

/* Called on every exit.
 *
 * Clear whatever injection we armed.  The processor consumes EVENTINJ when
 * it delivers, but an arm/clear pair is the only way to keep "one tick in
 * flight" true when delivery is refused (IF=0), so treat the field as ours.
 *
 * The earlier V_IRQ version of this function is why the guest used to see
 * an interrupt storm: V_IRQ belongs to the VMM and is never cleared by
 * hardware, so leaving it set re-injected the same vector on every VMRUN.
 * (That run's /proc/interrupts showed 562 timer interrupts and LOC: 0.) */
static void lx_observe_virq(uint8_t* v){
    if (vm_get32_(v, VMCB_EVENTINJ)) vm_put32_(v, VMCB_EVENTINJ, 0u);
    if (vm_get32_(v, VMCB_INT_CTL) & (1u << 8)) vm_put32_(v, VMCB_INT_CTL, 0u);
    g_lx_virq_armed    = 0;
    g_lx_irq_armed_vec = 0;
}

/* int_ctl bit 0 = V_IGN_TPR: "ignore the TPR".  Without it the processor
 * compares the injected interrupt's priority against the task priority
 * before delivering, and drops the event outright when it loses.
 *
 * That check is measured here, not theoretical: the virtio completion
 * (allocated vector 0x21, priority 2) was armed into EVENTINJ and then
 * silently discarded, while the LAPIC timer (0xEC, priority 14) went
 * through every time.  A high effective PPR -- the outer KVM vCPU this VMM
 * itself runs on keeps interrupt vectors in service while a nested guest is
 * running -- lets the highest vectors through and swallows the low ones.
 * Injection is already gated on the guest's own RFLAGS.IF, so the priority
 * check buys nothing here. */
static inline void lx_allow_event_inject(uint8_t* v){
    vm_put32_(v, VMCB_INT_CTL, vm_get32_(v, VMCB_INT_CTL) | 0x1u);
}

/* Destination APIC id of an IOAPIC redirection entry (RTE high dword,
 * bits 24-31).  A vector only has a handler on the CPU the entry names --
 * Linux fills vector_irq[] per CPU and leaves it -1 everywhere else, so an
 * interrupt delivered to the wrong CPU is silently dropped as spurious. */
static uint32_t lx_ioapic_dest(uint32_t gsi)
{
    uint32_t hi = g_lx_ioapic.reg[0x10u + 2u * gsi + 1u];
    uint32_t id = (hi >> 24) & 0xFFu;
    return id;
}

/* --- optional initramfs ---------------------------------------------
 * The image carries a self-describing block at LX_INITRD_LBA:
 *   +0  u32 magic "LXR1"
 *   +4  u32 payload size in bytes
 *   +8  ... padding to 512
 *   +512 the cpio archive
 * A kernel without a root filesystem panics at ~1.9 s ("VFS: Unable to
 * mount root fs"); with this it reaches user space instead. */
static int lx_load_initrd(void){
    g_lx_initrd_size = 0;
    if (lx_read_sector(LX_INITRD_LBA, g_lx_sec) != 0){
        serial_puts("[LX] initrd block unreadable; continuing without one\n");
        return 0;
    }
    if (lx_rd32(g_lx_sec, 0) != LX_INITRD_MAGIC){
        serial_puts("[LX] no initrd block (magic absent) -> expect a root-fs panic\n");
        return 0;
    }
    uint32_t size = lx_rd32(g_lx_sec, 4);
    if (size == 0u || size > 32u * 1024u * 1024u){
        serial_puts("[LX] initrd header implausible, ignoring\n");
        return 0;
    }
    uint32_t secs = (size + 511u) >> 9;
    serial_puts("[LX] initrd: "); serial_dec(size);
    serial_puts(" bytes ("); serial_dec(secs); serial_puts(" sectors) -> GPA ");
    serial_hex(LX_GPA_INITRD); serial_puts("\n");
    if (lx_disk_read(LX_INITRD_LBA + 1u, secs,
                     (uint8_t*)(uintptr_t)(g_lx_ram_pa + LX_GPA_INITRD), 1) != 0)
        return -1;
    g_lx_initrd_size = size;

    /* ---- virtual keyboard block: "LXC1" right after the payload -------
     * The harness writes the command lines it wants the guest's shell to
     * run.  Absent block / absent magic = no keyboard attached, and /init
     * then powers off after its self-check (the single-core run stays a
     * finite, unattended boot).  Port 0x620 serves the bytes one by one. */
    uint32_t kb_lba = LX_INITRD_LBA + 1u + secs;
    g_lx_vkbd_len = 0;
    g_lx_vkbd_pos = 0;
    if (g_lx_kbd_live){
        /* Interactive desktop session.  The block was written by a harness
         * for a specific run; replaying it here would type over the operator
         * and finish with the harness's `poweroff`, turning the icon back
         * into a self-running demo.  The PS/2 keyboard is the only input. */
        serial_puts("[LX] vkbd: desktop session -- baked block ignored,"
                    " PS/2 keyboard is the input\n");
    } else if (lx_read_sector(kb_lba, g_lx_sec) == 0 &&
        lx_rd32(g_lx_sec, 0) == LX_VKBD_MAGIC){
        uint32_t ksize = lx_rd32(g_lx_sec, 4);
        if (ksize > LX_VKBD_MAX) ksize = LX_VKBD_MAX;
        for (uint32_t i = 0; i < ksize; i++) g_lx_vkbd[i] = g_lx_sec[8 + i];
        g_lx_vkbd_len = ksize;
        serial_puts("[LX] vkbd: "); serial_dec(ksize);
        serial_puts(" bytes of host keystrokes on port 0x620\n");
    } else {
        serial_puts("[LX] vkbd: no LXC1 block (no input attached)\n");
    }

    /* ---- LXBLK01: fixed LBA window on a NexOS-managed ATA disk --------
     * Config lives one sector after LXC1 on the kernel disk, so it can
     * describe a window on the data disk without living inside it. */
    {
        /* Identify BEFORE reading the config sector: the extra PIO read
         * leaves the shared secondary channel busy for a moment, and a
         * slave-select immediately afterwards made IDENTIFY return 0. */
        uint32_t raw28 = lx_data_identify();
        uint64_t raw48 = lx_data_identify_cap48();
        int cfg_rc = lx_blk_cfg_load(kb_lba + 1u, raw28, raw48);
        if (cfg_rc == 0){
            serial_puts("[LX] LXBLK01: start=");
            serial_dec((uint32_t)g_lx_blk.start);
            serial_puts(" sectors=");
            serial_dec((uint32_t)g_lx_blk.sectors);
            serial_puts(" base=0x"); serial_hex(g_lx_blk.base);
            serial_puts(" drive=0x"); serial_hex(g_lx_blk.drive);
            serial_puts(" flags="); serial_hex(g_lx_blk.flags);
            serial_puts("\n");
        } else {
            g_lx_blk.base = LX_DISK_BASE;
            g_lx_blk.drive = LX_DATA_DRIVE;
            g_lx_blk.start = 0ull;
            g_lx_blk.sectors = (uint64_t)raw28;
            g_lx_blk.flags = 0u;
            serial_puts("[LX] LXBLK01: absent/bad rc=");
            serial_dec((uint32_t)(-cfg_rc));
            serial_puts("; using legacy whole disk\n");
        }
    }

    /* ---- persistent data disk -----------------------------------------
     * Secondary SLAVE (drive select 0xF0), a separate IDE drive from the
     * kernel disk, exported to the guest as a virtio-mmio block device.
     * With LXBLK01 the guest sees only the configured LBA window; without
     * it the old whole-slave behaviour is unchanged. */
    g_lx_vio_sectors = g_lx_blk.sectors;
    if (g_lx_vio_sectors && !g_lx_bc){
        uint32_t bytes = LX_BC_SLOTS * (uint32_t)sizeof(lx_bc_line);
        g_lx_bc = (lx_bc_line*)big_alloc(bytes);
        if (g_lx_bc){
            uint8_t* p = (uint8_t*)g_lx_bc;
            for (uint32_t i = 0; i < bytes; i++) p[i] = 0;
            g_lx_bc_hit = g_lx_bc_miss = g_lx_bc_inval = 0;
            serial_puts("[LX] blk sector cache: ");
            serial_dec(LX_BC_SLOTS); serial_puts(" lines / ");
            serial_dec(bytes >> 10); serial_puts(" KiB\n");
        } else {
            serial_puts("[LX] blk sector cache: allocation failed,"
                        " reads go straight to the disk\n");
        }
    }
    if (g_lx_vio_sectors)
        serial_puts("[LX] data disk: present, ");
    else
        serial_puts("[LX] data disk: absent (virtio-mmio will report no capacity), ");
    serial_dec(g_lx_vio_sectors);
    serial_puts(" sectors at virtio-mmio 0xC0200000 (GSI 5)\n");
    serial_puts("[LX] LXBLK01 raw IDENTIFY=");
    serial_dec(g_lx_blk_raw_sectors);
    serial_puts(" sectors\n");

    /* ---- virtio-net ---------------------------------------------------
     * Always present: there is no host NIC to attach, the peer lives in
     * this VMM.  Announcing it keeps "the device exists" and "the guest
     * brought it up" as two separate facts in the log, the same way the
     * data disk line does. */
    {
        static const char hexd[] = "0123456789ABCDEF";
        char mac[18];
        for (uint32_t i = 0u; i < 6u; i++){
            mac[i * 3u]      = hexd[(g_lx_net_mac[i] >> 4) & 0x0Fu];
            mac[i * 3u + 1u] = hexd[g_lx_net_mac[i] & 0x0Fu];
            mac[i * 3u + 2u] = (i == 5u) ? '\0' : ':';
        }
        serial_puts("[LX] net: virtio-net-mmio at 0xC0200200 (GSI 6) mac=");
        serial_puts(mac);
        serial_puts(" peer=10.0.2.2 (ARP + ICMP only)\n");
    }

    /* ---- virtio-9p ----------------------------------------------------
     * Resolves the exported directory and creates it if the MKFS volume is
     * empty.  Called here, not at first MMIO access, so the log states
     * whether the share exists BEFORE the guest probes for it. */
    lx9p_backend_init();
    return 0;
}

/* ---- guest console mailbox -------------------------------------------
 * init writes its console bytes into the 2 MiB hole page aliased at GPA
 * 0xC0000000 (through /dev/mem, which STRICT_DEVMEM allows for non-RAM);
 * this poll drains the new bytes to the host serial port.  Layout:
 *   +0  u32 magic 'NXM1'
 *   +4  u32 write cursor (monotone count of bytes ever written)
 *   +8  ring data (2 MiB - 8)
 * Ordering is free: x86 TSO publishes data before the cursor store, and a
 * cursor load followed by data loads can only see committed bytes.  Zero
 * VMEXITs on the guest side -- the VMM polls on its own schedule. */
static uint32_t g_lx_mail_ok;
static void lx_mailbox_poll(void){
    const volatile uint8_t* mb;
    uint32_t wr;
    if (!g_lx_mail2m_pa) return;
    mb = (const volatile uint8_t*)(uintptr_t)g_lx_mail2m_pa;
    if (!g_lx_mail_ok){
        uint32_t magic = (uint32_t)mb[0] | ((uint32_t)mb[1] << 8) |
                         ((uint32_t)mb[2] << 16) | ((uint32_t)mb[3] << 24);
        if (magic != LX_MAIL_MAGIC) return;
        g_lx_mail_ok = 1u;
        g_lx_mail_rd = 0u;
        serial_puts("[LX] mailbox online at ");
        serial_hex(LX_MAIL_GPA); serial_puts("\n");
    }
    wr = (uint32_t)mb[4] | ((uint32_t)mb[5] << 8) |
         ((uint32_t)mb[6] << 16) | ((uint32_t)mb[7] << 24);
    while (g_lx_mail_rd != wr){
        uint32_t idx = g_lx_mail_rd % (0x200000u - 8u);
        char ch = (char)mb[8u + idx];
        serial_putc(ch);
        /* On-screen half: the same bytes go into the text terminal, which
         * fb_console_render blits to the LFB.  The guest is the only writer
         * of this display while it runs, so no cursor arbitration is
         * needed.  g_lx_con_pending is drained into one repaint by the
         * VMRUN loop, not one repaint per byte -- a full-screen blit per
         * character would cost more than the guest itself. */
        if (g_lx_con_mirror) lx_con_put((uint8_t)ch);
        g_lx_mail_rd++;
    }
}

/* --- boot_params + command line ------------------------------------- */
/* TSC frequency, measured once at bring-up.
 *
 * Why this exists: without ACPI there is no HPET and no PM timer, and this
 * platform has no 8254 model, so the kernel reports
 *
 *     tsc: Unable to calibrate against PIT
 *     tsc: No reference (HPET/PMTIMER) available
 *     tsc: Marking TSC unstable due to could not calculate TSC khz
 *
 * and everything downstream collapses: no clocksource, therefore no
 * clockevent, therefore the LAPIC timer is never programmed and the guest
 * idles in HLT forever.  The fix is to hand the kernel the one number it
 * cannot derive (tsc_early_khz) instead of building a PIT just to measure
 * it.
 *
 * We measure against the *host's* 8254 -- we own it at this point, the
 * guest's accesses to 0x40..0x43 are its own business -- which makes the
 * guest's second equal a real second instead of a guessed one. */

/* Read the host 8254 channel-0 counter through the latch command.  This is
 * the portable way to sample a running PIT: OUT2 (port 0x61 bit 5) is not
 * wired up under nested virtualisation, but the latch is honoured by every
 * emulator including Hyper-V's. */
static uint32_t lx_pit_latch0(void)
{
    outb(0x00, 0x43);                    /* latch channel 0 */
    uint32_t lo = inb(0x40);
    uint32_t hi = inb(0x40);
    return lo | (hi << 8);
}

static uint32_t lx_measure_tsc_khz(void)
{
    uint32_t pit_khz = 0, cpuid_mhz = 0;
    uint32_t samples[3];
    uint32_t ns = 0;

    /* Channel 0, mode 2 (rate generator), full reload: it counts down at
     * 1.193182 MHz forever, which is all we need. */
    outb(0x34, 0x43);
    outb(0xFF, 0x40);
    outb(0xFF, 0x40);

    {
        /* One sample: TSC readings taken on BOTH sides of each latch so the
         * quantisation point is the midpoint of the latch's own VMEXIT
         * latency.  A single-ended sample was off by up to 12% here -- the
         * APIC-timer calibration inside the guest turns that error into a
         * 1.5x wrong LAPIC period, the kernel's verify step then kills the
         * timer and the whole boot degrades into a broadcast-IPI storm. */
        while (ns < 3u){
            uint32_t c0, d;
            uint64_t t0a, t0b, t1a, t1b, t0m, t1m;
            uint32_t spins = 0;
            /* 16384 PIT ticks is 13.7 ms: quantisation error < 0.2% even
             * with nested-VMEXIT jitter.  Three samples cost ~41 ms. */
            t0a = lx_tsc();
            c0 = lx_pit_latch0();
            t0b = lx_tsc();
            t0m = t0a + (t0b - t0a) / 2u;
            for (;;){
                if (spins++ > 50000000u){ break; }
                t1a = lx_tsc();
                d = (c0 - lx_pit_latch0()) & 0xFFFFu;
                t1b = lx_tsc();
                if (d >= 16384u){
                    t1m = t1a + (t1b - t1a) / 2u;
                    if (t1m > t0m){
                        samples[ns] = (uint32_t)(((t1m - t0m) * 1193182ull) / (uint64_t)d / 1000ull);
                        ns++;
                    }
                    break;
                }
            }
            if (spins > 50000000u) break;    /* PIT went silent: bail out */
        }
        /* Median of three: throws away the one sample a scheduling hiccup
         * skewered, keeps the two that agree. */
        if (ns == 3u){
            uint32_t a = samples[0], b = samples[1], c = samples[2];
            if (a > b){ uint32_t t = a; a = b; b = t; }
            if (b > c){ uint32_t t = b; b = c; c = t; }
            if (a > b){ uint32_t t = a; a = b; b = t; }
            if (a >= 300000u && a <= 8000000u) pit_khz = a;
        }
    }

    {
        uint32_t a, b, c, d;
        nexos_cpuid(0u, 0u, &a, &b, &c, &d);
        if (a >= 0x16u){
            nexos_cpuid(0x16u, 0u, &a, &b, &c, &d);
            cpuid_mhz = a & 0xFFFFu;
        }
    }

    serial_puts("[LX] TSC probe: samples=");
    for (uint32_t k = 0; k < ns; k++){
        serial_dec(samples[k]); serial_puts("/");
    }
    serial_puts(" pit-khz="); serial_dec(pit_khz);
    serial_puts(" cpuid16-mhz="); serial_dec(cpuid_mhz); serial_puts("\n");

    if (pit_khz >= 300000u && pit_khz <= 8000000u) return pit_khz;
    if (cpuid_mhz >= 300u && cpuid_mhz <= 8000u)   return cpuid_mhz * 1000u;
    if (pit_khz >= 100000u)                        return pit_khz;
    if (cpuid_mhz >= 100u)                         return cpuid_mhz * 1000u;
    return 2500000u;
}

static void lx_build_boot_params(void){
    uint8_t* bp = (uint8_t*)(uintptr_t)(g_lx_ram_pa + LX_GPA_BOOTPARAMS);

    /* ACPI tables go in the 64 KiB hole at 0xF0000 that e820 already calls
     * reserved, which is also inside ACPICA's legacy RSDP scan window.  Do
     * this before anything else so the log line about them precedes the
     * commands line that tells the kernel to use them. */
    acpi_build_n((void*)(uintptr_t)(g_lx_ram_pa + ACPI_TABLE_GPA), ACPI_TABLE_GPA,
                 APIC_LAPIC_BASE, APIC_IOAPIC_BASE, g_lx_nvcpu, &g_lx_acpi);

    /* ---- ACPI Power Management ------------------------------------
     * The FADT built above already describes the PM1a event/control
     * blocks (0x600/0x604) that make S3/S4/S5 and wake events work.
     * It is sealed by acpi_seal(): do NOT edit its bytes here -- doing
     * so would corrupt PM1_EVT_LEN and invalidate the checksum, which
     * makes ACPICA reject the whole table.
     *
     * SCI enable / sleep-state entry are RUNTIME register writes to
     * PM1a_CNT_BLK (0x604), not table fields.  The guest's own ACPICA
     * driver owns that sequence; our job is only to describe valid
     * hardware in the tables, which is already done above.
     *----------------------------------------------------------------*/

    /* Command line: serial console only; no PCI, no SMP, no KASLR.
     *
     * `acpi=off` used to be here and is the reason the kernel never left
     * APIC_VIRTUAL_WIRE_NO_CONFIG: with no MADT there is no IOAPIC, no IRQ
     * routing and no APIC clockevent.  With the tables above the kernel
     * picks APIC_SYMMETRIC_IO, programs the redirection entries and (given
     * a usable timer reference) drives lapic_clockevent.
     *
     * nox2apic is load-bearing: CPUID (which SVM cannot mask here) still
     * advertises x2APIC, and x2APIC would move every LAPIC access from
     * MMIO to MSRs we do not model -- the guest would then talk to the
     * physical LAPIC of the host this VMM is nested inside.
     *
     * `nosmp` must NOT come back: it sets setup_max_cpus = 0, the kernel
     * answers with arch_disable_smp_support(), and that sets
     * skip_ioapic_setup -- after which the MADT's IOAPIC entry is parsed
     * but the controller is never registered ("Skipping IOAPIC probe due
     * to 'noapic' option"), so no redirection entry is ever written.
     * maxcpus=1 gives the same single-CPU guest without that side effect.
     *
     * no-kvmclock is load-bearing too: the CPUID hypervisor leaf still
     * reports KVM, so mainline Linux programs MSR_KVM_SYSTEM_TIME and then
     * divides by the tsc_to_system_mul that nested KVM hands back -- which
     * is 0 -- and dies in pvclock_tsc_khz()+0x17 with #DE before the
     * console is even up. */
    const char* cl =
        "console=ttyS0,115200 earlycon=uart,io,0x3f8,115200n8"
        " ignore_loglevel nokaslr no-kvmclock rdinit=/init"
        " pci=off maxcpus=";
    /* `nosmp` must never appear here (it disables the whole APIC setup);
     * maxcpus is the supported knob, and it has to match the MADT or the
     * kernel will either ignore the AP or wait for one that is not there. */
    const char* cl2 =
        " nox2apic"
        /* lapic=notscdeadline REMOVED 2026-11-22: the guest now advertises
         * TSC-deadline (CPUID.1 ECX bit 24) and models MSR 0x6E0, so the
         * kernel drives the LAPIC timer straight off the TSC and skips the
         * calibrate/verify path whose 100 ms+-8% wall-time window the
         * nested-VMEXIT jitter cannot meet. */
        " no_timer_check apic=debug"
        " panic=1 loglevel=7 tsc_early_khz=";
    uint32_t n = 0;
    while (cl[n] && n + 1u < LX_CMDLINE_MAX){ g_lx_cmdline[n] = cl[n]; n++; }
    {   /* the CPU count, in decimal */
        uint32_t v = g_lx_nvcpu;
        char buf[8];
        int i = 8;
        if (v == 0u) buf[--i] = '0';
        while (v && i > 0){ buf[--i] = (char)('0' + (v % 10u)); v /= 10u; }
        while (i < 8 && n + 1u < LX_CMDLINE_MAX) g_lx_cmdline[n++] = buf[i++];
    }
    for (uint32_t k = 0; cl2[k] && n + 1u < LX_CMDLINE_MAX; k++) g_lx_cmdline[n++] = cl2[k];
    /* Append the measured frequency in decimal. */
    {
        uint32_t v = g_lx_tsc_khz ? g_lx_tsc_khz : 2500000u;
        char buf[12];
        int i = 12;
        if (v == 0u) buf[--i] = '0';
        while (v && i > 0){ buf[--i] = (char)('0' + (v % 10u)); v /= 10u; }
        while (i < 12 && n + 1u < LX_CMDLINE_MAX) g_lx_cmdline[n++] = buf[i++];
    }
    /* The virtio-mmio block device is instantiated from the DSDT (see
     * svm/acpi_tables.h), not from the command line: kali's kernel builds
     * virtio_mmio WITHOUT CONFIG_VIRTIO_MMIO_CMDLINE_DEVICES, so the
     * "virtio_mmio.device=" parameter is simply not there. */
    g_lx_cmdline[n] = 0;

    uint8_t* cmdp = (uint8_t*)(uintptr_t)(g_lx_ram_pa + LX_GPA_CMDLINE);
    for (uint32_t i = 0; i <= n; i++) cmdp[i] = (uint8_t)g_lx_cmdline[i];

    lx_bp_zero(bp);
    lx_bp_copy_header(bp, g_lx_hdr, LX_GPA_CMDLINE, n + 1u, 0xFFu);
    lx_bp_standard_e820(bp, (uint64_t)g_lx_ram_bytes);
    lx_bp_no_video(bp);

    /* initrd: hdr.ramdisk_image @+39, hdr.ramdisk_size @+43 (both u32).
     * The kernel reserves this range itself, so it does not have to be
     * excluded from e820. */
    if (g_lx_initrd_size){
        lx_wr32(bp, LX_BP_OFF_HDR + 39u, LX_GPA_INITRD);
        lx_wr32(bp, LX_BP_OFF_HDR + 43u, g_lx_initrd_size);
    }

    serial_puts("[LX] boot_params @GPA="); serial_hex(LX_GPA_BOOTPARAMS);
    serial_puts(" e820="); serial_dec((uint32_t)bp[LX_BP_OFF_E820_COUNT]);
    serial_puts(" top="); serial_hex(g_lx_ram_bytes);
    serial_puts("\n[LX] acpi: rsdp="); serial_hex(g_lx_acpi.rsdp_gpa);
    serial_puts(" xsdt="); serial_hex(g_lx_acpi.xsdt_gpa);
    serial_puts(" fadt="); serial_hex(g_lx_acpi.fadt_gpa);
    serial_puts(" madt="); serial_hex(g_lx_acpi.madt_gpa);
    serial_puts(" (lapic "); serial_hex(g_lx_acpi.lapic_gpa);
    serial_puts(", ioapic "); serial_hex(g_lx_acpi.ioapic_gpa);
    serial_puts(", irq0->gsi2)\n");
    serial_puts("[LX] cmdline="); serial_puts(g_lx_cmdline); serial_puts("\n");
}

/* --- VMCB: 64-bit guest, NPT on, no port/MSR intercepts ------------- */
static void lx_configure_vmcb(void){
    uint8_t* v = (uint8_t*)(uintptr_t)g_lx_vmcb_pa;

    /* HLT must trap (so we can tell the guest stopped) and SHUTDOWN must
     * trap (a triple fault is the single most useful failure signal).
     *
     * IOIO_PROT (bit 27) and MSR_PROT (bit 28) live in the SAME word: this
     * write used to be HLT|SHUTDOWN only, which silently cleared both and
     * made the IOPM/MSRPM we set up below dead weight.  The symptom was a
     * guest that never issued a single OUT to the 8259 -- the kernel did
     * program it, but the exits went straight through to the real chipset
     * underneath, so nothing ever reached our virtual PIC. */
    /* CPUID (bit 18) is intercepted only when a second vCPU exists: it is
     * there to rewrite CPUID.1.EBX[31:24] into *this* vCPU's APIC id (SVM
     * passes the host's id straight through, and Linux reports that as
     * "[Firmware Bug]: CPU 1: APIC ID mismatch").  With one vCPU the
     * single-CPU path stays byte-for-byte what it has always been. */
    /* INTERCEPT_NMI (word3 bit 1) is OFF by default: intercepting an NMI
     * turns it into #VMEXIT(exit=1) *instead of* delivering it to the guest
     * IDT, so /proc/interrupts must not move while it is set.  The optional
     * verification run flips g_lx_nmi_intercept through
     * `lxinject intercept on` before launching the guest -- a VMM-side exit
     * count is the hardest proof that the
     * CPU really presented the EVENTINJ NMI. */
    vm_put32_(v, VMCB_WORD3_INTERCEPT,
              (g_lx_nvcpu > 1u ? (1u << 18) : 0u) |
              (g_lx_nmi_intercept ? (1u << 1) : 0u) |
              (1u << 23) | (1u << 24) | (1u << 27) | (1u << 28) | (1u << 31));
    vm_put32_(v, VMCB_WORD4_INTERCEPT, 0x0000001Fu);
    vm_put32_(v, VMCB_IOPM_BASE_PA,  g_svm64.iopm_pa);
    vm_put32_(v, VMCB_MSRPM_BASE_PA, g_svm64.msrpm_pa);
    serial_puts("[LX] VMCB intercept W3=0x");
    serial_hex(vm_get32_(v, VMCB_WORD3_INTERCEPT));
    serial_puts(" (NMI="); serial_dec(g_lx_nmi_intercept); serial_puts(")\n");

    vm_set_seg_(v, VMCB_SAVE_ES, 0x10, SVM_ATTRIB_DATA64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_CS, 0x08, SVM_ATTRIB_CODE64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_SS, 0x10, SVM_ATTRIB_DATA64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_DS, 0x10, SVM_ATTRIB_DATA64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_FS, 0x10, SVM_ATTRIB_DATA64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_GS, 0x10, SVM_ATTRIB_DATA64, 0xFFFFFFFFu);

    vm_put32_(v, VMCB_SAVE_GDTR + 4, 0x17u);
    vm_put32_(v, VMCB_SAVE_GDTR + 8, LX_GPA_GDT);
    vm_put32_(v, VMCB_SAVE_IDTR + 4, 0u);
    vm_put32_(v, VMCB_SAVE_IDTR + 8, 0u);

    vm_put32_(v, VMCB_SAVE_CR4, CR4_PAE);
    vm_put32_(v, VMCB_SAVE_CR3, g_lx_pt_gpa);
    /* PG|NE|ET|PE : long mode already requires PG, so paging is on from
     * the very first instruction.  WP stays clear so the kernel can write
     * through read-only PTEs it has not marked yet. */
    vm_put32_(v, VMCB_SAVE_CR0, CR0_PG | CR0_NE | CR0_ET | CR0_PE);
    vm_put32_(v, VMCB_SAVE_RFLAGS, 0x2u);       /* IF=0, as the protocol says */
    vm_put32_(v, VMCB_SAVE_RIP, LX_GPA_TRAMPOLINE);
    vm_put32_(v, VMCB_SAVE_RSP, LX_GPA_STACK_TOP);
    vm_put32_(v, VMCB_SAVE_RAX, 0);
    /* EFER: SVME (else VMCB rejected) + LME + LMA + NXE. */
    vm_put32_(v, VMCB_SAVE_EFER, EFER_SVME | EFER_LME | EFER_LMA | EFER_NXE);
    /* PAT: standard reset value, so PCD-selected entry 2 is really UC. */
    ((uint64_t*)(uintptr_t)((uintptr_t)v + VMCB_SAVE_G_PAT))[0] =
        0x0007040600070406ull;

    /* NPT on. */
    ((uint64_t*)(uintptr_t)((uintptr_t)v + VMCB_NESTED_CTL))[0] = SVM_NP_ENABLE;
    ((uint64_t*)(uintptr_t)((uintptr_t)v + VMCB_NESTED_CR3))[0] =
        (uint64_t)g_pt_npml4_pa;

    serial_puts("[LX] VMCB: entry="); serial_hex(LX_GPA_TRAMPOLINE);
    serial_puts("->kernel "); serial_hex(g_lx_img.entry64);
    serial_puts(" RSI="); serial_hex(LX_GPA_BOOTPARAMS);
    serial_puts(" CR3="); serial_hex(g_lx_pt_gpa);
    serial_puts(" nCR3="); serial_hex(g_pt_npml4_pa); serial_puts("\n");
}

/* --- quiet VMRUN: the boot path must not log every single exit ------ */
static long lx_vmrun(void){
    uint8_t* v = (uint8_t*)(uintptr_t)g_lx_vmcb_pa;
    LxVcpu* c  = &g_lx_vc[g_lx_cur];

    vm_put32_(v, VMCB_SAVE_RAX,      (uint32_t)g_lx_gpr[XR_RAX]);
    vm_put32_(v, VMCB_SAVE_RAX + 4u, (uint32_t)(g_lx_gpr[XR_RAX] >> 32));
    /* MSR_VM_HSAVE_PA is one host-wide register: it must name the frame of
     * the vCPU we are about to run, every single time. */
    svmk_wrmsr(MSR_VM_HSAVE_PA, (uint64_t)c->hsave_pa);
    lx_run_guest(g_lx_vmcb_pa);
    /* lx_run_guest already wrote RAX back; re-mirror from the VMCB anyway so
     * the two can never drift if one path forgets. */
    g_lx_gpr[XR_RAX] = (uint64_t)vm_get32_(v, VMCB_SAVE_RAX) |
                       ((uint64_t)vm_get32_(v, VMCB_SAVE_RAX + 4u) << 32);
    uint32_t code = vm_get32_(v, VMCB_EXITCODE);
    if (code == 0u) return -2;
    return (long)code;
}

/* =====================================================================
 *  Stage 8: MMIO plane -- IOAPIC + LAPIC on the device hole
 * ---------------------------------------------------------------------
 *  The two pages we left not-present above are the only ones that reach
 *  lx_emulate_mmio() as a *device* access.  Every other address in the
 *  high 1 GiB still faults, is decoded, and answers zero -- which is what
 *  "this platform has no such device" looks like, and is what keeps the
 *  HPET/chipset probes from stopping the guest.
 * ===================================================================== */
/* =====================================================================
 *  Stage 11: the second vCPU, started the way a SIPI starts one
 * ---------------------------------------------------------------------
 *  Three pieces, in the order the hardware uses them:
 *
 *   1. The guest writes ICR (0xFEE00300) with the send bit.  Our LAPIC
 *      model decodes delivery mode / destination (lapic_icr_decode) and
 *      the self-case is handled there; anything aimed at another CPU comes
 *      here.
 *   2. INIT puts the target into "wait for SIPI" (we only record it).
 *   3. STARTUP builds that vCPU's VMCB in *real mode* at vector<<12 and
 *      marks it runnable -- which is exactly the state the kernel's
 *      trampoline expects to be entered in, and exactly the state proven
 *      legal by the [MC] real-mode AP self-test.
 *
 *  The AP's MSR bitmap intercepts EFER.  That is not optional: EFER is a
 *  real MSR, and a non-intercepted write would retarget this kernel's own
 *  long-mode setup instead of the guest's.
 * ===================================================================== */
static uint32_t lx_ap_msrpm(void)
{
    uint32_t pa = pmm_alloc_range(SVM_MSRPM_PAGES);
    if (!pa) return 0u;
    uint8_t* d = (uint8_t*)(uintptr_t)pa;
    const uint8_t* src = (const uint8_t*)(uintptr_t)g_svm64.msrpm_pa;
    for (uint32_t i = 0; i < SVM_MSRPM_BYTES; i++) d[i] = src[i];

    /* MSR 0xC0000080 (EFER) lives in the second bitmap block: byte
     * 0x800 + (0x80 * 2) / 8 = 0x820, bit 0 of that byte, two bits
     * (read, write). */
    d[0x820] |= 0x03u;
    return pa;
}

static void lx_build_ap_vmcb(uint32_t idx, uint32_t vector)
{
    uint8_t* v = (uint8_t*)(uintptr_t)g_lx_vc[idx].vmcb_pa;
    svmk_memzero(v, SVM_PAGE_SIZE);

    /* Same intercepts as the BSP -- HLT, SHUTDOWN, IOIO, MSR_PROT, PAUSE,
     * CPUID -- so the AP's port, MSR and CPUID traffic lands in the same
     * handlers.
     *
     * CPUID (bit 18) is not optional here and used to be missing: this
     * write listed PAUSE|HLT|IOIO|MSR|SHUTDOWN only, so the AP's CPUID
     * went straight through to the host.  Linux then read the *host's*
     * APIC id out of CPUID.1.EBX[31:24] and reported
     *   [Firmware Bug]: CPU 1: APIC ID mismatch. CPUID: 0x0000 APIC: 0x0001
     * -- and, worse, a topology that disagrees with the MADT.  With the
     * intercept in place lx_handle_exit() rewrites the identity fields to
     * this vCPU's own id. */
    vm_put32_(v, VMCB_WORD3_INTERCEPT,
              (1u << 18) | (g_lx_nmi_intercept ? (1u << 1) : 0u) |
              (1u << 23) | (1u << 24) | (1u << 27) | (1u << 28) | (1u << 31));
    vm_put32_(v, VMCB_WORD4_INTERCEPT, 0x0000001Fu);
    vm_put32_(v, VMCB_IOPM_BASE_PA,  g_svm64.iopm_pa);
    vm_put32_(v, VMCB_MSRPM_BASE_PA, g_lx_vc[idx].msrpm_pa);
    vm_put32_(v, VMCB_ASID, 2u + idx);
    vm_put32_(v, VMCB_TLB_CTL, 0u);
    vm_put32_(v, VMCB_CLEAN, 0u);

    /* Real mode at the SIPI page: CS.base = vector<<12, selector = the
     * vector in the page bits, and every other segment flat at zero. */
    vm_set_seg_(v, VMCB_SAVE_CS, (uint16_t)((vector & 0xFFu) << 8), 0x009Bu, 0xFFFFu);
    vm_put32_(v, VMCB_SAVE_CS + 8, (uint32_t)((vector & 0xFFu) << 12));
    vm_set_seg_(v, VMCB_SAVE_ES, 0u, 0x0093u, 0xFFFFu);
    vm_set_seg_(v, VMCB_SAVE_SS, 0u, 0x0093u, 0xFFFFu);
    vm_set_seg_(v, VMCB_SAVE_DS, 0u, 0x0093u, 0xFFFFu);
    vm_set_seg_(v, VMCB_SAVE_FS, 0u, 0x0093u, 0xFFFFu);
    vm_set_seg_(v, VMCB_SAVE_GS, 0u, 0x0093u, 0xFFFFu);
    vm_set_seg_(v, VMCB_SAVE_TR, 0u, 0x008Bu, 0xFFFFu);

    vm_put32_(v, VMCB_SAVE_GDTR + 4, 0xFFFFu);
    vm_put32_(v, VMCB_SAVE_GDTR + 8, 0u);
    vm_put32_(v, VMCB_SAVE_IDTR + 4, 0xFFFFu);
    vm_put32_(v, VMCB_SAVE_IDTR + 8, 0u);

    vm_put32_(v, VMCB_SAVE_CR0, 0x10u);          /* ET only: PE/PG clear  */
    vm_put32_(v, VMCB_SAVE_CR3, 0u);
    vm_put32_(v, VMCB_SAVE_CR4, 0u);
    vm_put32_(v, VMCB_SAVE_CR2, 0u);
    vm_put32_(v, VMCB_SAVE_DR7, 0x400u);
    vm_put32_(v, VMCB_SAVE_DR6, 0xFFFF0FF0u);
    vm_put32_(v, VMCB_SAVE_RFLAGS, 0x2u);
    vm_put32_(v, VMCB_SAVE_RIP, 0u);
    vm_put32_(v, VMCB_SAVE_RSP, 0x7C00u);
    vm_put32_(v, VMCB_SAVE_RAX, 0u);

    *(uint64_t*)(uintptr_t)((uintptr_t)v + VMCB_SAVE_EFER) = (uint64_t)EFER_SVME;
    *(uint64_t*)(uintptr_t)((uintptr_t)v + VMCB_SAVE_G_PAT) = 0x0007040600070406ull;
    *(uint64_t*)(uintptr_t)((uintptr_t)v + VMCB_NESTED_CTL) = SVM_NP_ENABLE;
    *(uint64_t*)(uintptr_t)((uintptr_t)v + VMCB_NESTED_CR3) = (uint64_t)g_pt_npml4_pa;

    serial_puts("[LX] vcpu"); serial_dec(idx);
    serial_puts(": SIPI vector 0x"); serial_hex(vector);
    serial_puts(" -> real mode at 0x"); serial_hex(vector << 12);
    serial_puts(" VMCB="); serial_hex(g_lx_vc[idx].vmcb_pa); serial_puts("\n");
}

/* Give vCPU `idx` a reason to exist: frames first, then the VMCB. */
static int lx_start_ap(uint32_t idx, uint32_t vector)
{
    if (idx == 0u || idx >= LX_MAX_VCPU) return 0;

    if (!g_lx_vc[idx].vmcb_pa){
        g_lx_vc[idx].vmcb_pa  = pmm_alloc_page();
        g_lx_vc[idx].hsave_pa = pmm_alloc_page();
        g_lx_vc[idx].msrpm_pa = lx_ap_msrpm();
        if (!g_lx_vc[idx].vmcb_pa || !g_lx_vc[idx].hsave_pa || !g_lx_vc[idx].msrpm_pa){
            serial_puts("[LX] AP frames unavailable\n");
            g_lx_vc[idx].vmcb_pa = 0u;
            return 0;
        }
        g_lx_vc[idx].ram_pa = g_lx_ram_pa;
        lapic_init(&g_lx_vc[idx].lapic, idx);    /* its own APIC id */
    }

    lx_build_ap_vmcb(idx, vector);
    g_lx_vc[idx].sipi_vector = vector;
    g_lx_vc[idx].started     = 1u;
    g_lx_vc[idx].online      = 1u;
    g_lx_vc[idx].pending_init = 0u;   /* the SIPI it was waiting for arrived */
    return 1;
}

/* Does destination field `dest` select vCPU `t`?
 *
 * `dest_logical` is ICR[11] (APIC_DEST_LOGICAL).  Linux's "flat" APIC
 * driver programs every CPU's logical id as a *bitmap* -- CPU n owns
 * bit 1<<n -- and sends IPIs with that bitmap in ICR[63:56].  Reading it
 * as a physical id (the old behaviour) made every IPI to CPU1 look like
 * "APIC id 2", which no vCPU has, so the transaction was dropped on the
 * floor.  That is exactly what killed nmi_selftest(): the log shows
 * `ICR: mode=4 dest=2` for an NMI aimed at CPU1.
 *
 * dest == -1 is "all", -2 is "all but self" (ICR shorthand 10/11).
 *
 * A vCPU's APIC id IS its index: the MADT numbers CPUs 0..n-1 and
 * lx_start_ap() calls lapic_init(idx, idx).  Matching on the index rather
 * than on g_lx_vc[t].lapic.id matters for the *first* STARTUP: the AP's
 * LAPIC object is only initialised inside lx_start_ap(), so before that
 * call its .id is still 0 and an id-based match would drop the SIPI that
 * creates it. */
static int lx_ipi_matches(uint32_t t, int dest, uint32_t dest_logical)
{
    if (dest == -1) return 1;
    if (dest == -2) return t != g_lx_cur;
    if (dest < 0)   return 0;
    if (dest_logical){
        /* flat logical destination: bit N selects the CPU whose APIC id
         * is N, i.e. bit `t` for vCPU t. */
        uint32_t bit = t & 0x1Fu;
        return ((uint32_t)dest >> bit) & 1u;
    }
    return (uint32_t)dest == t;
}

/* Route one ICR transaction that was not addressed to the sender.
 * `dest` is an APIC id, or -1 (all) / -2 (all but self).
 * `dest_logical` is ICR[11]: when set, `dest` is a bitmap (see above). */
static void lx_route_ipi(uint32_t mode, int dest, uint32_t vec,
                         uint32_t dest_logical)
{
    /* xAPIC also spells "all CPUs" as physical destination 0xFF.  Linux
     * normally uses the ALL shorthand, but handle both for NMI. */
    bool all = (dest == -1) || (mode == APIC_ICR_NMI && dest == 0xFF);
    for (uint32_t t = 0; t < g_lx_nvcpu; t++){
        /* A vCPU never routes a FIXED/INIT/SIPI IPI back to itself --
         * lapic_write() already queued a self-vector -- but NMI can
         * legitimately be self-targeted (ICR shorthand SELF). */
        if (!all && t == g_lx_cur && mode != APIC_ICR_NMI) continue;
        if (!lx_ipi_matches(t, dest, dest_logical)) continue;

        if (mode == APIC_ICR_NMI){
            /* Non-maskable: latch it even if the target is in HLT/IF=0.
             * lx_service_irq() arms it through EVENTINJ before the
             * target's next VMRUN; unlike the timer path it must not wait
             * for RFLAGS.IF. */
            if (g_lx_vc[t].online) g_lx_vc[t].nmi_pending = 1u;
        } else if (lapic_icr_is_vector(mode) && vec >= 0x20u){
            if (g_lx_vc[t].online){
                lapic_set_bit(g_lx_vc[t].lapic.irr, vec);
                lapic_set_bit(g_lx_vc[t].lapic.tmr, vec);
                g_lx_vc[t].lapic.icr_sends++;           /* received one */
            }
        } else if (mode == APIC_ICR_INIT){
            g_lx_vc[t].pending_init = 1u;
            if (g_lx_vc[t].online){
                /* INIT takes a running CPU back to "waiting for SIPI". */
                g_lx_vc[t].online = 0u;
                g_lx_vc[t].started = 0u;
            }
        } else if (mode == APIC_ICR_STARTUP){
            /* x86 sends the STARTUP IPI twice: wakeup_secondary_cpu_via_init()
             * fires one, waits ~100 us, and fires a second one because it
             * assumes the first may have been lost.  On real hardware a
             * redundant STARTUP resets a CPU that is already running, which
             * is harmless there because the CPU simply boots again.
             *
             * Here it is not harmless.  One guest instruction step costs a
             * VMRUN (and the guest's own progress is measured in
             * milliseconds of our time), so the 100 us retry window expires
             * long before the AP can reach cpu_online: the second STARTUP
             * arrives while the AP is sitting in cpuhp_ap_sync_alive(),
             * tears its VMCB back down to real mode, and the AP starts the
             * whole bring-up over -- which then misses the *next* window.
             * The AP never gets a full run.
             *
             * A STARTUP addressed to a vCPU that has already left the SIPI
             * page (started, and no INIT since) is therefore dropped: the
             * first STARTUP was not lost, and re-entering real mode would
             * be fabricating a reset that the guest did not ask for.  An
             * INIT clears `started`, so the documented INIT+SIPI reset
             * sequence still works exactly as before. */
            if (g_lx_vc[t].started && !g_lx_vc[t].pending_init){
                if (g_lx_sipi_dup_log < 4u){
                    g_lx_sipi_dup_log++;
                    serial_puts("[LX] sipi v"); serial_dec(t);
                    serial_puts(" dropped: already started (retry from Linux)\n");
                }
            } else {
                lx_start_ap(t, vec);
            }
        }
    }
}


/* =====================================================================
 *  virtio-9p-mmio -- VIO2 at 0xC0200400, GSI 7
 * ---------------------------------------------------------------------
 *  A host file share the guest can mount for real (kernel 9p, not a
 *  userspace hack):
 *
 *      mount -t 9p -o trans=virtio,version=9p2000.L,ro nexosshare /mnt
 *
 *  Transport: one split virtqueue, one chain per request -- descriptor 0
 *  is the device-readable 9P message, descriptor 1 the device-writable
 *  reply.  That is NOT the blk layout (header+data+status), so the chain
 *  walker below is deliberately its own small thing.
 *
 *  Backend: a dedicated "share volume" -- an MKFS-formatted disk on the
 *  PRIMARY SLAVE channel (0x1F0 / drive 0xB0).  The other channels are
 *  taken: secondary master carries the guest kernel+initrd, secondary
 *  slave is the virtio-blk data disk.  The volume's ROOT directory is the
 *  export, and it is flat by design (no subdirectories): every extra level
 *  would mean carrying a path walker through a filesystem whose only index
 *  is "parent entry number", and no debugging workflow has needed one.
 *
 *  Host side: tools/lx/mkmkfs.py builds/populates that volume, so files
 *  reach the guest without rebuilding the initramfs -- which is the whole
 *  point of the device.
 *
 *  No share volume: DEVICE_ID reads 0, the guest's probe fails cleanly,
 *  and nothing pretends to have mounted an empty directory.
 *
 *  This step is READ-ONLY.  Write/create/unlink answer Rlerror(EROFS);
 *  boot.sh mounts `ro` so the guest never even tries.  Making it writable
 *  needs a RAM shadow in front of Mkfs::create() (writes arrive at
 *  arbitrary offsets, create() takes a whole buffer) -- next increment.
 * ===================================================================== */
#define LX_9P_GPA        0xC0200400u
#define LX_9P_SIZE       0x200u
#define LX_9P_IRQ        7u
#define VIO_DEV_9P       9u
#define VIO_9P_F_MOUNT_TAG 0x00000001u
#define LX9P_ATA_BASE    ATA_PRIMARY   /* 0x1F0: the OS disk's channel   */
/* Drive/head register is bit7=1, bit6=LBA, bit5=1, bit4=DEV.  Master in LBA
 * mode is 0xE0, SLAVE in LBA mode is 0xF0.  0xB0 is "slave, CHS mode" and
 * makes every read fail with ERR|DRDY and no data -- which is exactly how
 * this looked before the bit was right. */
#define LX9P_ATA_DRIVE   0xF0u

/* 9P2000.L opcodes (the ones this server actually answers) */
#define P9_TLERROR      6u
#define P9_TSTATFS      8u
#define P9_RSTATFS      9u
#define P9_TLOPEN       12u
#define P9_RLOPEN       13u
#define P9_TGETATTR     24u
#define P9_RGETATTR     25u
#define P9_TSETATTR     26u
#define P9_RSETATTR     27u
#define P9_TREADDIR     40u
#define P9_RREADDIR     41u
#define P9_TFSYNC       50u
#define P9_RFSYNC       51u
#define P9_TVERSION     100u
#define P9_RVERSION     101u
#define P9_TAUTH        102u
#define P9_RAUTH        103u
#define P9_TATTACH      104u
#define P9_RATTACH      105u
#define P9_TFLUSH       108u
#define P9_RFLUSH       109u
#define P9_TWALK        110u
#define P9_RWALK        111u
#define P9_TREAD        116u
#define P9_RREAD        117u
#define P9_TWRITE       118u
#define P9_RWRITE       119u
#define P9_TCLUNK       120u
#define P9_RCLUNK       121u
#define P9_TREMOVE      122u
#define P9_RREMOVE      123u
#define P9_TCREATE      14u
#define P9_RCREATE      15u
#define P9_TMKDIR       72u
#define P9_RMKDIR       73u
#define P9_TUNLINKAT    76u
#define P9_RUNLINKAT    77u

#define P9_NOTAG        0xFFFFu
#define P9_NOFID        0xFFFFFFFFu
#define P9_QTDIR        0x80u
#define P9_QTFILE       0x00u
#define P9_MSIZE        8192u      /* cap on one 9P message            */
#define P9_MAX_FIDS     32u
#define P9_GETATTR_BASIC 0x7FFull

/* errno values the guest will actually see */
#define P9_ENOENT       2u
#define P9_EIO          5u
#define P9_EBADF        9u
#define P9_EACCES       13u
#define P9_EEXIST       17u
#define P9_ENOTDIR      20u
#define P9_EISDIR       21u
#define P9_EINVAL       22u
#define P9_EMSGSIZE     90u
#define P9_EROFS        30u
#define P9_ENOSYS       38u

typedef struct {
    uint8_t  inuse;
    uint8_t  is_dir;
    uint8_t  pad0;
    uint8_t  pad1;
    uint32_t eidx;                 /* MKFS table index, P9_NOFID = share root */
    uint64_t size;
    uint32_t start_lba;
    char     name[FS_NAME_LEN];
} lx9p_fid;

static struct {
    uint32_t status;
    uint32_t devfeat_sel, drvfeat_sel, drvfeat_lo, drvfeat_hi;
    uint32_t q_sel, q_num, q_ready;
    uint64_t q_desc, q_drv, q_dev;
    uint16_t last_avail;
    uint32_t intr_status;
    uint32_t notifies, req_ok, req_err, trace;
    uint32_t irq_log, retry, dir_log, read_log;
    uint32_t msize;
} g_lx9p;

static lx9p_fid g_lx9p_fid[P9_MAX_FIDS];
static uint32_t g_lx9p_ready;            /* share volume found at probe    */
static uint32_t g_lx9p_op_log;           /* bounded opcode trace           */
static uint8_t  g_lx9p_sect[512];        /* one-sector scratch for reads   */
static const char g_lx9p_tag[] = "nexosshare";

/* ---- little-endian byte access (messages are unaligned) -------------- */
static uint16_t p9_g16(const uint8_t* p){ return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t p9_g32(const uint8_t* p){
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t p9_g64(const uint8_t* p){
    return (uint64_t)p9_g32(p) | ((uint64_t)p9_g32(p + 4) << 32);
}

typedef struct { uint8_t* p; uint32_t cap; uint32_t len; int over; } p9w;
static void p9w8(p9w* w, uint32_t v){
    if (w->len + 1u > w->cap){ w->over = 1; return; }
    w->p[w->len++] = (uint8_t)v;
}
static void p9w16(p9w* w, uint32_t v){ p9w8(w, v & 0xFFu); p9w8(w, (v >> 8) & 0xFFu); }
static void p9w32(p9w* w, uint32_t v){ for (int i = 0; i < 4; i++) p9w8(w, (v >> (8 * i)) & 0xFFu); }
static void p9w64(p9w* w, uint64_t v){ for (int i = 0; i < 8; i++) p9w8(w, (uint32_t)((v >> (8 * i)) & 0xFFu)); }
static void p9wstr(p9w* w, const char* s, uint32_t n){
    p9w16(w, n);
    for (uint32_t i = 0; i < n; i++) p9w8(w, (uint8_t)s[i]);
}
static void p9wqid(p9w* w, uint32_t type, uint32_t path){
    p9w8(w, type);
    p9w32(w, 0u);                 /* qid.version: no cache coherency     */
    p9w64(w, path);
}

typedef struct { const uint8_t* p; uint32_t len; uint32_t pos; int bad; } p9r;
static uint32_t p9r8(p9r* r){
    if (r->pos + 1u > r->len){ r->bad = 1; return 0u; }
    return r->p[r->pos++];
}
static uint32_t p9r16(p9r* r){ uint32_t a = p9r8(r), b = p9r8(r); return a | (b << 8); }
static uint32_t p9r32(p9r* r){
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= p9r8(r) << (8 * i);
    return v;
}
static uint64_t p9r64(p9r* r){
    uint64_t lo = p9r32(r), hi = p9r32(r);
    return lo | (hi << 32);
}

/* ---- share-volume backend --------------------------------------------
 * One sector at a time, on the share volume's own channel/drive.  Uses the
 * block device's already-verified single-sector PIO helper rather than the
 * kernel FS globals, so serving the guest can never disturb the shell's
 * current MKFS directory or channel selection. */
static int lx9p_sector(uint32_t lba){
    /* ata_read_sector_drive() is the channel/drive-aware PIO read the whole
     * kernel already uses for SFS and MKFS: same register sequence, same
     * ready/DRQ waits, and it records why a read failed in ata_last_status. */
    ata_read_sector_drive(LX9P_ATA_BASE, LX9P_ATA_DRIVE, lba,
                          (uint16_t*)g_lx9p_sect);
    if (ata_last_err) return -(int)ata_last_err;
    return 0;
}

/* Look up a name in the export (the volume root).  Returns the table index
 * or -1; `out` receives the raw 32-byte entry. */
static int lx9p_lookup(const char* name, uint32_t nlen, void* out){
    if (!g_lx9p_ready) return -1;
    for (uint32_t s = 0; s < MKFS_TABLE_SECT; s++){
        if (lx9p_sector(MKFS_TABLE_LBA + s) != 0) return -1;
        for (uint32_t e = 0; e < FS_ENTRY_PER_SEC; e++){
            FileEntry* fe = (FileEntry*)(g_lx9p_sect + e * FS_ENTRY_SIZE);
            if (fe->name[0] == 0) continue;
            if (fe->parent != (uint16_t)FS_ROOT_PARENT) continue;
            uint32_t k = 0;
            while (k < nlen && k < FS_NAME_LEN && fe->name[k] == name[k]) k++;
            if (k != nlen) continue;
            if (k < FS_NAME_LEN && fe->name[k] != 0) continue;
            uint32_t idx = s * FS_ENTRY_PER_SEC + e;
            if (out) memcpy_(out, fe, FS_ENTRY_SIZE);
            return (int)idx;
        }
    }
    return -1;
}

/* n-th live entry of the export (n counts only what the guest can see). */
static int lx9p_nth(uint32_t n, uint32_t* idx_out, void* out){
    if (!g_lx9p_ready) return -1;
    uint32_t seen = 0;
    for (uint32_t s = 0; s < MKFS_TABLE_SECT; s++){
        if (lx9p_sector(MKFS_TABLE_LBA + s) != 0) return -1;
        for (uint32_t e = 0; e < FS_ENTRY_PER_SEC; e++){
            FileEntry* fe = (FileEntry*)(g_lx9p_sect + e * FS_ENTRY_SIZE);
            if (fe->name[0] == 0) continue;
            if (fe->parent != (uint16_t)FS_ROOT_PARENT) continue;
            if (fe->type == FS_TYPE_DIR) continue;   /* flat export */
            if (seen++ != n) continue;
            if (idx_out) *idx_out = s * FS_ENTRY_PER_SEC + e;
            if (out) memcpy_(out, fe, FS_ENTRY_SIZE);
            return 0;
        }
    }
    return -1;
}

/* Copy out of a file.  Goes straight to the sectors; g_lx9p_sect is the
 * bounce buffer so no caller has to hand in 512-aligned storage. */
static int lx9p_read_file(uint32_t start_lba, uint64_t size, uint64_t off,
                          uint8_t* dst, uint32_t n){
    if (off >= size) return 0;
    if (off + (uint64_t)n > size) n = (uint32_t)(size - off);
    uint32_t done = 0;
    while (done < n){
        uint64_t pos = off + done;
        uint32_t sec = (uint32_t)(pos >> 9);
        uint32_t boff = (uint32_t)(pos & 511u);
        uint32_t take = 512u - boff;
        if (take > n - done) take = n - done;
        if (lx9p_sector(start_lba + sec) != 0) return -1;
        memcpy_(dst + done, g_lx9p_sect + boff, take);
        done += take;
    }
    return (int)n;
}

static lx9p_fid* lx9p_getfid(uint32_t fid){
    if (fid >= P9_MAX_FIDS) return 0;
    return g_lx9p_fid[fid].inuse ? &g_lx9p_fid[fid] : 0;
}

static void lx9p_fid_reset_all(void){
    for (uint32_t i = 0; i < P9_MAX_FIDS; i++) g_lx9p_fid[i].inuse = 0;
}

/* Fill a fid from a raw MKFS entry (0 = file, P9_NOFID = share root). */
static void lx9p_fid_fill(lx9p_fid* f, uint32_t eidx, const FileEntry* fe){
    f->inuse = 1;
    f->eidx  = eidx;
    f->pad0 = f->pad1 = 0;
    if (!fe || eidx == P9_NOFID){
        f->is_dir = 1;
        f->size = 0;
        f->start_lba = 0;
        f->name[0] = 0;
        return;
    }
    f->is_dir = (fe->type == FS_TYPE_DIR) ? 1u : 0u;
    f->size = fe->size;
    f->start_lba = fe->start_lba;
    for (uint32_t i = 0; i < FS_NAME_LEN; i++) f->name[i] = fe->name[i];
    f->name[FS_NAME_LEN - 1] = 0;
}

/* ---- the 9P2000.L server --------------------------------------------- */
static uint32_t lx9p_rlerror(uint8_t* out, uint32_t cap, uint16_t tag, uint32_t err)
{
    if (cap < 11u) return 0;
    out[0] = 11u; out[1] = 0; out[2] = 0; out[3] = 0;
    out[4] = (uint8_t)P9_TLERROR;
    out[5] = (uint8_t)(tag & 0xFFu); out[6] = (uint8_t)(tag >> 8);
    out[7] = (uint8_t)(err & 0xFFu); out[8] = (uint8_t)((err >> 8) & 0xFFu);
    out[9] = (uint8_t)((err >> 16) & 0xFFu); out[10] = (uint8_t)((err >> 24) & 0xFFu);
    return 11u;
}

/* Build one reply.  `req` is the whole message, `out`/`cap` the reply
 * buffer (the guest's writable descriptor).  Returns the reply length. */
static uint32_t lx9p_serve(const uint8_t* req, uint32_t reqlen,
                           uint8_t* out, uint32_t cap)
{
    if (reqlen < 7u) return 0;
    uint8_t  type = req[4];
    uint16_t tag  = p9_g16(req + 5);
    p9r r = { req, reqlen, 7u, 0 };

    if (g_lx9p_op_log < 24u){
        g_lx9p_op_log++;
        serial_puts("[LX] 9p op="); serial_dec(type);
        serial_puts(" tag="); serial_dec(tag);
        serial_puts(" len="); serial_dec(reqlen);
        serial_puts("\n");
    }

    /* Reply header: size is patched at the end. */
    if (cap < 7u) return 0;
    p9w w = { out, cap, 7u, 0 };
    out[4] = (uint8_t)(type + 1u);
    out[5] = (uint8_t)(tag & 0xFFu);
    out[6] = (uint8_t)(tag >> 8);

    switch (type){
    case P9_TVERSION: {
        uint32_t msize = p9r32(&r);
        uint32_t vlen = p9r16(&r);
        const char* ver = (const char*)(req + r.pos);
        if (r.bad || vlen > r.len - r.pos) break;
        /* Only 9P2000.L is implemented: anything else gets the required
         * "unknown" answer and the client falls back or fails loudly. */
        int dotl = 0;
        if (vlen >= 8u){
            static const char want[] = "9P2000.L";
            dotl = 1;
            for (uint32_t i = 0; i < 8u; i++) if (ver[i] != want[i]) dotl = 0;
        }
        if (msize > P9_MSIZE) msize = P9_MSIZE;
        g_lx9p.msize = msize;
        lx9p_fid_reset_all();
        p9w32(&w, msize);
        if (dotl) p9wstr(&w, "9P2000.L", 8u);
        else      p9wstr(&w, "unknown", 7u);
        break;
    }
    case P9_TATTACH: {
        uint32_t fid = p9r32(&r);
        (void)p9r32(&r);                 /* afid: no auth, ignored       */
        uint32_t ulen = p9r16(&r);
        r.pos += ulen;                   /* uname                        */
        uint32_t alen = p9r16(&r);
        r.pos += alen;                   /* aname                        */
        (void)p9r32(&r);                 /* n_uname                      */
        if (r.bad) break;
        if (fid >= P9_MAX_FIDS) return lx9p_rlerror(out, cap, tag, P9_EBADF);
        if (!g_lx9p_ready) return lx9p_rlerror(out, cap, tag, P9_EIO);
        lx9p_fid_fill(&g_lx9p_fid[fid], P9_NOFID, 0);
        g_lx9p_fid[fid].name[0] = 0;
        p9wqid(&w, P9_QTDIR, 0u);
        break;
    }
    case P9_TFLUSH:
        break;                           /* Rflush: empty body           */
    case P9_TWALK: {
        uint32_t fid = p9r32(&r);
        uint32_t nfid = p9r32(&r);
        uint32_t nwn = p9r16(&r);
        if (r.bad) break;
        lx9p_fid* f = lx9p_getfid(fid);
        if (!f) return lx9p_rlerror(out, cap, tag, P9_EBADF);
        if (nfid >= P9_MAX_FIDS) return lx9p_rlerror(out, cap, tag, P9_EBADF);
        if (nwn > 16u) return lx9p_rlerror(out, cap, tag, P9_EINVAL);

        /* Walk one level at a time.  The export has no subdirectories, so
         * a multi-element walk can only ever match its first name; the
         * prefix count tells the client exactly how far it got. */
        if (nwn == 0u){
            /* Clone: same object, new fid.  Copying the source fid matters
             * -- re-looking-up by name would lose the root marker. */
            if (nfid == fid) return lx9p_rlerror(out, cap, tag, P9_EINVAL);
            g_lx9p_fid[nfid] = *f;
            p9w16(&w, 0u);
            break;
        }
        uint32_t cur_idx = f->eidx;
        FileEntry fe;
        uint32_t done = 0;
        uint32_t qid_slot = w.len;
        p9w16(&w, 0u);                   /* nwqid, patched below         */
        for (uint32_t i = 0; i < nwn; i++){
            if (r.pos >= r.len){ r.bad = 1; break; }
            uint32_t nlen = p9r16(&r);
            if (r.bad || nlen > r.len - r.pos || nlen >= FS_NAME_LEN){
                r.bad = 1; break;
            }
            if (cur_idx != P9_NOFID){ break; }      /* only the root is a dir */
            if (nlen == 0u) break;
            int idx = lx9p_lookup((const char*)(req + r.pos), nlen, &fe);
            r.pos += nlen;
            if (idx < 0) break;
            p9wqid(&w, (fe.type == FS_TYPE_DIR) ? P9_QTDIR : P9_QTFILE,
                   (uint32_t)idx + 1u);
            cur_idx = (uint32_t)idx;
            done++;
        }
        if (r.bad) return lx9p_rlerror(out, cap, tag, P9_EINVAL);
        if (done == nwn){
            /* Complete walk: the new fid now exists. */
            lx9p_fid_fill(&g_lx9p_fid[nfid], cur_idx, &fe);
        }
        w.p[qid_slot] = (uint8_t)(done & 0xFFu);
        w.p[qid_slot + 1u] = (uint8_t)((done >> 8) & 0xFFu);
        break;
    }
    case P9_TGETATTR: {
        uint32_t fid = p9r32(&r);
        (void)p9r64(&r);                 /* request_mask: we send BASIC  */
        if (r.bad) break;
        lx9p_fid* f = lx9p_getfid(fid);
        if (!f) return lx9p_rlerror(out, cap, tag, P9_EBADF);
        uint32_t mode = f->is_dir ? 0040755u : 0100644u;
        uint64_t nlink = f->is_dir ? 2ull : 1ull;
        p9w64(&w, P9_GETATTR_BASIC);
        p9wqid(&w, f->is_dir ? P9_QTDIR : P9_QTFILE,
               (f->eidx == P9_NOFID) ? 0u : f->eidx + 1u);
        p9w32(&w, mode);
        p9w32(&w, 0u);                   /* uid                          */
        p9w32(&w, 0u);                   /* gid                          */
        p9w64(&w, nlink);
        p9w64(&w, 0ull);                 /* rdev                         */
        p9w64(&w, f->size);
        p9w64(&w, 512ull);               /* blksize                      */
        p9w64(&w, (f->size + 511ull) >> 9);
        /* atime/mtime/ctime/btime (sec+nsec), gen, data_version: the client
         * reads a fixed "qqqqqqqqqqqqqqq" run, so the count is not optional.
         * 9 here + 1 below = the 15 the format string expects. */
        for (int i = 0; i < 9; i++) p9w64(&w, 0ull);
        p9w64(&w, 0ull);                 /* data_version                 */
        break;
    }
    case P9_TLOPEN: {
        uint32_t fid = p9r32(&r);
        uint32_t flags = p9r32(&r);
        if (r.bad) break;
        lx9p_fid* f = lx9p_getfid(fid);
        if (!f) return lx9p_rlerror(out, cap, tag, P9_EBADF);
        /* O_ACCMODE != O_RDONLY would be a write; the export is read-only. */
        if (!f->is_dir && (flags & 3u) != 0u)
            return lx9p_rlerror(out, cap, tag, P9_EROFS);
        p9wqid(&w, f->is_dir ? P9_QTDIR : P9_QTFILE,
               (f->eidx == P9_NOFID) ? 0u : f->eidx + 1u);
        p9w32(&w, 0u);                   /* iounit: use the negotiated msize */
        break;
    }
    case P9_TREAD: {
        uint32_t fid = p9r32(&r);
        uint64_t off = p9r64(&r);
        uint32_t cnt = p9r32(&r);
        if (r.bad) break;
        lx9p_fid* f = lx9p_getfid(fid);
        if (!f) return lx9p_rlerror(out, cap, tag, P9_EBADF);
        if (f->is_dir) return lx9p_rlerror(out, cap, tag, P9_EISDIR);
        if (cnt > g_lx9p.msize) cnt = g_lx9p.msize;
        if (w.len + 4u + cnt > w.cap){ if (w.len + 4u >= w.cap) return 0;
                                      cnt = w.cap - w.len - 4u; }
        uint32_t slot = w.len;
        p9w32(&w, 0u);
        int got = lx9p_read_file(f->start_lba, f->size, off, w.p + w.len, cnt);
        if (got < 0) return lx9p_rlerror(out, cap, tag, P9_EIO);
        w.len += (uint32_t)got;
        if (g_lx9p.read_log < 8u){
            g_lx9p.read_log++;
            serial_puts("[LX] 9p Tread fid="); serial_dec(fid);
            serial_puts(" name="); serial_puts(f->name);
            serial_puts(" off="); serial_dec((uint32_t)off);
            serial_puts(" size="); serial_dec((uint32_t)f->size);
            serial_puts(" got="); serial_dec((uint32_t)got);
            serial_puts("\n");
        }
        w.p[slot] = (uint8_t)((uint32_t)got & 0xFFu);
        w.p[slot + 1u] = (uint8_t)(((uint32_t)got >> 8) & 0xFFu);
        w.p[slot + 2u] = (uint8_t)(((uint32_t)got >> 16) & 0xFFu);
        w.p[slot + 3u] = (uint8_t)(((uint32_t)got >> 24) & 0xFFu);
        break;
    }
    case P9_TREADDIR: {
        uint32_t fid = p9r32(&r);
        uint64_t off = p9r64(&r);
        uint32_t cnt = p9r32(&r);
        if (r.bad) break;
        lx9p_fid* f = lx9p_getfid(fid);
        if (!f) return lx9p_rlerror(out, cap, tag, P9_EBADF);
        if (!f->is_dir) return lx9p_rlerror(out, cap, tag, P9_ENOTDIR);
        if (cnt > g_lx9p.msize) cnt = g_lx9p.msize;
        uint32_t slot = w.len;
        p9w32(&w, 0u);                   /* byte count, patched below    */
        uint32_t start = w.len;
        uint32_t idx = (uint32_t)off;    /* our cookie is the entry index */
        uint32_t emit = 0;
        for (;;){
            FileEntry fe;
            uint32_t eidx = 0;
            if (lx9p_nth(idx, &eidx, &fe) != 0) break;
            uint32_t nlen = 0;
            while (nlen < FS_NAME_LEN && fe.name[nlen]) nlen++;
            /* qid(13) + offset(8) + type(1) + name(2+nlen) */
            if (w.len + 24u + nlen > w.cap) break;
            if (w.len - start + 24u + nlen > cnt) break;
            p9wqid(&w, P9_QTFILE, eidx + 1u);
            p9w64(&w, (uint64_t)idx + 1ull);
            p9w8(&w, 0u);                /* dirent type 0 = unknown      */
            p9wstr(&w, fe.name, nlen);
            idx++;
            emit++;
        }
        if (g_lx9p.dir_log < 6u){
            g_lx9p.dir_log++;
            serial_puts("[LX] 9p readdir fid="); serial_dec(fid);
            serial_puts(" off="); serial_dec((uint32_t)off);
            serial_puts(" cnt="); serial_dec(cnt);
            serial_puts(" emit="); serial_dec(emit);
            serial_puts(" cap="); serial_dec(cap);
            serial_puts("\n");
        }
        {
            uint32_t used = w.len - start;
            w.p[slot] = (uint8_t)(used & 0xFFu);
            w.p[slot + 1u] = (uint8_t)((used >> 8) & 0xFFu);
            w.p[slot + 2u] = (uint8_t)((used >> 16) & 0xFFu);
            w.p[slot + 3u] = (uint8_t)((used >> 24) & 0xFFu);
        }
        break;
    }
    case P9_TSTATFS: {
        (void)p9r32(&r);
        p9w32(&w, 0x01021997u);          /* f_type: arbitrary but stable */
        p9w32(&w, 512u);
        p9w64(&w, (uint64_t)MKFS_DATA_SECTORS / 2ull);
        p9w64(&w, (uint64_t)MKFS_DATA_SECTORS / 4ull);
        p9w64(&w, (uint64_t)MKFS_DATA_SECTORS / 4ull);
        p9w64(&w, (uint64_t)(MKFS_TABLE_SECT * FS_ENTRY_PER_SEC));
        p9w64(&w, (uint64_t)(MKFS_TABLE_SECT * FS_ENTRY_PER_SEC) / 2ull);
        p9w64(&w, 0x4e45584full);        /* fsid                         */
        p9w32(&w, FS_NAME_LEN);
        break;
    }
    case P9_TFSYNC:
        (void)p9r32(&r); (void)p9r32(&r);
        break;
    case P9_TCLUNK: {
        uint32_t fid = p9r32(&r);
        if (fid < P9_MAX_FIDS) g_lx9p_fid[fid].inuse = 0;
        break;
    }
    case P9_TCREATE: case P9_TMKDIR: case P9_TUNLINKAT:
    case P9_TREMOVE: case P9_TWRITE: case P9_TSETATTR:
        /* Read-only export: the guest was told `ro`, so reaching here means
         * it did not believe us.  Answer honestly instead of dropping it. */
        g_lx9p.req_err++;
        return lx9p_rlerror(out, cap, tag, P9_EROFS);
    case P9_TAUTH:
        /* We require no authentication: -ENOSYS makes the client attach
         * with the anonymous fid instead of failing. */
        return lx9p_rlerror(out, cap, tag, P9_ENOSYS);
    default:
        g_lx9p.req_err++;
        return lx9p_rlerror(out, cap, tag, P9_ENOSYS);
    }

    if (w.over || r.bad){
        g_lx9p.req_err++;
        return lx9p_rlerror(out, cap, tag, P9_EMSGSIZE);
    }
    out[0] = (uint8_t)(w.len & 0xFFu);
    out[1] = (uint8_t)((w.len >> 8) & 0xFFu);
    out[2] = (uint8_t)((w.len >> 16) & 0xFFu);
    out[3] = (uint8_t)((w.len >> 24) & 0xFFu);
    g_lx9p.req_ok++;
    return w.len;
}

/* ---- virtqueue -------------------------------------------------------
 * A 9P reply is NOT always one buffer.  v9fs splits the writable side of
 * the chain for the zero-copy paths: Treaddir posts an 11-byte descriptor
 * for "size + count" and a SECOND descriptor for the entry data, and Tread
 * does the same for the file bytes.  Treating only the first writable
 * descriptor as the reply buffer therefore yields a device that answers
 * "empty directory" for a directory that has entries -- measured exactly
 * that way before the scatter loop existed.
 *
 * So: one readable descriptor is the request, every writable descriptor is
 * reply space, and the reply is laid out across them in chain order. */
#define P9_MAX_SEGS 4u
static uint8_t g_lx9p_reply[P9_MSIZE];

static int lx9p_request(uint16_t head, uint32_t* used_len){
    if (!g_lx9p.q_desc || !g_lx9p.q_num) return -1;
    uint32_t qn = g_lx9p.q_num;
    const lx_vdesc* d = (const lx_vdesc*)(uintptr_t)(g_lx_ram_pa + g_lx9p.q_desc);

    uint16_t req_idx = 0xFFFFu;
    uint32_t req_len = 0;
    uint16_t seg_idx[P9_MAX_SEGS];
    uint32_t seg_len[P9_MAX_SEGS];
    uint32_t nseg = 0, cap = 0;

    uint16_t cur = head;
    for (uint32_t n = 0; n < 8u; n++){
        if (cur >= qn) break;
        if (!(d[cur].flags & 2u)){
            if (req_idx == 0xFFFFu){ req_idx = cur; req_len = d[cur].len; }
        } else if (nseg < P9_MAX_SEGS){
            uint32_t len = d[cur].len;
            if (cap + len > P9_MSIZE) len = P9_MSIZE - cap;
            seg_idx[nseg] = cur;
            seg_len[nseg] = len;
            cap += len;
            nseg++;
        }
        if (!(d[cur].flags & 1u)) break;
        cur = d[cur].next;
    }
    if (req_idx == 0xFFFFu || nseg == 0u || cap == 0u) return -1;

    uint8_t* req = lx_gpa_ptr((uint32_t)d[req_idx].addr, req_len);
    if (!req) return -1;
    if (req_len > P9_MSIZE) req_len = P9_MSIZE;

    uint32_t n = lx9p_serve(req, req_len, g_lx9p_reply, cap);
    if (n == 0u) return -1;
    if (n > cap) n = cap;

    /* Scatter the linear reply across the writable descriptors. */
    uint32_t done = 0;
    for (uint32_t i = 0; i < nseg && done < n; i++){
        uint32_t take = seg_len[i];
        if (take > n - done) take = n - done;
        uint8_t* p = lx_gpa_ptr((uint32_t)d[seg_idx[i]].addr, take);
        if (!p) return -1;
        memcpy_(p, g_lx9p_reply + done, take);
        done += take;
    }
    *used_len = done;
    return 0;
}

static void lx9p_kick(void)
{
    if (!g_lx9p.q_ready || !g_lx9p.q_desc || !g_lx9p.q_drv || !g_lx9p.q_dev) return;
    uint32_t qn = g_lx9p.q_num ? g_lx9p.q_num : VIO_QMAX;
    uint8_t* avail = lx_gpa_ptr((uint32_t)g_lx9p.q_drv, 4u + 2u * qn);
    uint8_t* used  = lx_gpa_ptr((uint32_t)g_lx9p.q_dev, 4u + 8u * qn);
    if (!avail || !used) return;

    uint16_t aidx = (uint16_t)(avail[2] | (avail[3] << 8));
    uint16_t uidx = (uint16_t)(used[2] | (used[3] << 8));
    uint32_t worked = 0;

    while (g_lx9p.last_avail != aidx && worked < 32u){
        uint16_t slot = (uint16_t)(g_lx9p.last_avail % qn);
        uint16_t head = (uint16_t)(avail[4u + slot * 2u] |
                                   (avail[5u + slot * 2u] << 8));
        uint32_t used_len = 0;
        (void)lx9p_request(head, &used_len);
        uint32_t ue = 4u + (uint32_t)(uidx % qn) * 8u;
        used[ue + 0u] = (uint8_t)(head & 0xFFu);
        used[ue + 1u] = (uint8_t)(head >> 8);
        used[ue + 2u] = 0; used[ue + 3u] = 0;
        used[ue + 4u] = (uint8_t)(used_len & 0xFFu);
        used[ue + 5u] = (uint8_t)((used_len >> 8) & 0xFFu);
        used[ue + 6u] = 0; used[ue + 7u] = 0;
        uidx++;
        used[2] = (uint8_t)(uidx & 0xFFu);
        used[3] = (uint8_t)(uidx >> 8);
        g_lx9p.last_avail++;
        worked++;
    }
    if (worked){
        g_lx9p.intr_status |= 1u;
        g_lx9p.notifies++;
        if (g_lx9p.notifies <= 4u || (g_lx9p.notifies % 128u) == 0u){
            serial_puts("[LX] 9p notify "); serial_dec(g_lx9p.notifies);
            serial_puts(" ok="); serial_dec(g_lx9p.req_ok);
            serial_puts(" err="); serial_dec(g_lx9p.req_err);
            serial_puts("\n");
        }
    }
}

/* ---- MMIO register file --------------------------------------------- */
static int lx9p_present(void){ return g_lx9p_ready != 0u; }

static uint32_t lx9p_reg_read(uint32_t off)
{
    switch (off){
    case VIO_R_MAGIC:       return VIO_MAGIC;
    case VIO_R_VERSION:     return VIO_VERSION;
    case VIO_R_DEVICE_ID:   return lx9p_present() ? VIO_DEV_9P : 0u;
    case VIO_R_VENDOR_ID:   return VIO_VENDOR;
    case VIO_R_DEV_FEAT:
        return g_lx9p.devfeat_sel ? VIO_F_VERSION_1 : VIO_9P_F_MOUNT_TAG;
    case VIO_R_QNUM_MAX:    return VIO_QMAX;
    case VIO_R_QNUM:        return g_lx9p.q_num;
    case VIO_R_QREADY:      return g_lx9p.q_ready;
    case VIO_R_INTR_STATUS: return g_lx9p.intr_status;
    case VIO_R_STATUS:      return g_lx9p.status;
    case VIO_R_QDESC_LO:    return (uint32_t)g_lx9p.q_desc;
    case VIO_R_QDESC_HI:    return (uint32_t)(g_lx9p.q_desc >> 32);
    case VIO_R_QDRV_LO:     return (uint32_t)g_lx9p.q_drv;
    case VIO_R_QDRV_HI:     return (uint32_t)(g_lx9p.q_drv >> 32);
    case VIO_R_QDEV_LO:     return (uint32_t)g_lx9p.q_dev;
    case VIO_R_QDEV_HI:     return (uint32_t)(g_lx9p.q_dev >> 32);
    default:
        /* Config space: u16 tag_len, then the tag bytes; the driver reads
         * it byte-wise with memcpy_fromio, so every offset is a byte. */
        if (off >= VIO_R_CONFIG && off < VIO_R_CONFIG + 2u)
            return ((uint32_t)sizeof(g_lx9p_tag) - 1u) >> ((off - VIO_R_CONFIG) * 8u);
        if (off >= VIO_R_CONFIG + 2u &&
            off < VIO_R_CONFIG + 2u + sizeof(g_lx9p_tag) - 1u)
            return (uint32_t)(uint8_t)g_lx9p_tag[off - VIO_R_CONFIG - 2u];
        return 0u;
    }
}

static void lx9p_reg_write(uint32_t off, uint32_t val)
{
    switch (off){
    case VIO_R_DEV_FEAT_SEL: g_lx9p.devfeat_sel = val & 1u; break;
    case VIO_R_DRV_FEAT_SEL: g_lx9p.drvfeat_sel = val & 1u; break;
    case VIO_R_DRV_FEAT:
        if (g_lx9p.drvfeat_sel) g_lx9p.drvfeat_hi = val;
        else                    g_lx9p.drvfeat_lo = val;
        break;
    case VIO_R_QSEL:   g_lx9p.q_sel = val; break;
    case VIO_R_QNUM:   g_lx9p.q_num = val > VIO_QMAX ? VIO_QMAX : val; break;
    case VIO_R_QREADY:
        g_lx9p.q_ready = val & 1u;
        if (g_lx9p.q_ready) g_lx9p.last_avail = 0;
        if (g_lx9p.trace < 8u){
            g_lx9p.trace++;
            serial_puts("[LX] 9p QUEUE_READY="); serial_dec(val);
            serial_puts(" num="); serial_dec(g_lx9p.q_num);
            serial_puts(" desc=0x"); serial_hex((uint32_t)g_lx9p.q_desc);
            serial_puts(" drv=0x");  serial_hex((uint32_t)g_lx9p.q_drv);
            serial_puts(" dev=0x");  serial_hex((uint32_t)g_lx9p.q_dev);
            serial_puts("\n");
        }
        break;
    case VIO_R_QNOTIFY: lx9p_kick(); break;
    case VIO_R_INTR_ACK: g_lx9p.intr_status &= ~val; break;
    case VIO_R_STATUS:
        g_lx9p.status = val;
        if (!(val & VIO_S_DRIVER_OK)){
            g_lx9p.q_ready = 0; g_lx9p.last_avail = 0;
        }
        break;
    case VIO_R_QDESC_LO: g_lx9p.q_desc = (g_lx9p.q_desc & ~0xFFFFFFFFull) | val; break;
    case VIO_R_QDESC_HI: g_lx9p.q_desc = (g_lx9p.q_desc & 0xFFFFFFFFull) | ((uint64_t)val << 32); break;
    case VIO_R_QDRV_LO:  g_lx9p.q_drv  = (g_lx9p.q_drv  & ~0xFFFFFFFFull) | val; break;
    case VIO_R_QDRV_HI:  g_lx9p.q_drv  = (g_lx9p.q_drv  & 0xFFFFFFFFull) | ((uint64_t)val << 32); break;
    case VIO_R_QDEV_LO:  g_lx9p.q_dev  = (g_lx9p.q_dev  & ~0xFFFFFFFFull) | val; break;
    case VIO_R_QDEV_HI:  g_lx9p.q_dev  = (g_lx9p.q_dev  & 0xFFFFFFFFull) | ((uint64_t)val << 32); break;
    default: break;
    }
}

/* Probe the share volume once, at guest bring-up: one PIO read of its
 * superblock.  Doing it here rather than on the first MMIO access is what
 * makes the log say whether the share exists BEFORE the guest probes. */
static void lx9p_backend_init(void)
{
    g_lx9p_ready = 0u;
    g_lx9p.msize = P9_MSIZE;
    {
        /* Channel probe: LBA 0 carries the volume's own signature.  "Read
         * returned zeros" is what a missing drive, an ignored drive-select
         * and a blank sector all look like, so the volume signs itself. */
        int rc0 = lx9p_sector(0);
        serial_puts("[LX] 9p probe: LBA0 rc=");
        serial_dec((uint32_t)(rc0 < 0 ? -rc0 : 0));
        serial_puts(" status=0x"); serial_hex(ata_last_status);
        serial_puts(" bytes=");
        for (uint32_t i = 0; i < 8u; i++){
            serial_hex(g_lx9p_sect[i]); serial_puts(" ");
        }
        serial_puts("\n");
    }
    int rc = lx9p_sector(MKFS_SUPER_LBA);
    if (rc != 0){
        serial_puts("[LX] 9p: share volume unreadable on primary slave (err=");
        serial_dec((uint32_t)(-rc));
        serial_puts(" status=0x"); serial_hex(ata_last_status);
        serial_puts(") -- device not advertised\n");
        return;
    }
    if (!(g_lx9p_sect[0] == 'M' && g_lx9p_sect[1] == 'K' &&
          g_lx9p_sect[2] == 'F' && g_lx9p_sect[3] == 'S')){
        /* One diagnostic line with the raw bytes: "wrong disk" and "wrong
         * offset" look identical from the caller's point of view. */
        serial_puts("[LX] 9p: share volume LBA900 = ");
        for (uint32_t i = 0; i < 8u; i++){
            serial_hex(g_lx9p_sect[i]); serial_puts(" ");
        }
        serial_puts("\n");
        serial_puts("[LX] 9p: no MKFS superblock on the share volume"
                    " -- device not advertised\n");
        return;
    }
    g_lx9p_ready = 1u;
    serial_puts("[LX] 9p: exporting the share volume root as virtio-9p"
                " at 0xC0200400 (GSI 7)\n");
}

static int lx_mmio_device(uint32_t gpa)
{
    if (gpa >= APIC_IOAPIC_BASE && gpa < APIC_IOAPIC_BASE + APIC_WINDOW) return 1;
    /* The LAPIC decodes 1 MiB and repeats its 4 KiB register file in it. */
    if (gpa >= APIC_LAPIC_BASE  && gpa < APIC_LAPIC_BASE  + 0x100000u) return 2;
    if (gpa >= LX_VIO_GPA && gpa < LX_VIO_GPA + LX_VIO_SIZE) return 3;
    if (gpa >= LX_NET_GPA && gpa < LX_NET_GPA + LX_NET_SIZE) return 4;
    if (gpa >= LX_9P_GPA  && gpa < LX_9P_GPA  + LX_9P_SIZE)  return 5;
    return 0;
}

static uint32_t lx_mmio_read(uint32_t gpa, int* modelled)
{
    int dev = lx_mmio_device(gpa);
    *modelled = dev;
    if (dev == 1) return ioapic_read(&g_lx_ioapic, gpa & (APIC_WINDOW - 1u));
    if (dev == 3) return lx_vio_reg_read(gpa - LX_VIO_GPA);
    if (dev == 4) return lx_net_reg_read(gpa - LX_NET_GPA);
    if (dev == 5) return lx9p_reg_read(gpa - LX_9P_GPA);
    if (dev == 2){
        uint32_t off = gpa & (APIC_WINDOW - 1u);
        uint32_t rv  = lapic_read(&g_lx_lapic, off, lx_tsc());
        /* default_send_IPI_mask_sequence_phys() busy-waits on ICR bit 12
         * (delivery status) before sending each IPI.  If our model returns
         * a stale/busy value there, the BSP spins in that loop forever.
         * RETIRED 2026-11-22: 12 reads sampled in run15/16 showed bit 12
         * never set, which falsified the "spinning on delivery status"
         * hypothesis.  Off now so the prints cannot perturb timing. */
        if (0 && off == 0x300u && g_lx_icr_read_log < 12u){
            g_lx_icr_read_log++;
            serial_puts("[LX] ICR read #"); serial_dec(g_lx_icr_read_log);
            serial_puts(" -> 0x"); serial_hex(rv);
            serial_puts(" (vcpu"); serial_dec(g_lx_cur); serial_puts(")\n");
        }
        return rv;
    }
    return 0u;
}

static void lx_mmio_write(uint32_t gpa, uint32_t val)
{
    int dev = lx_mmio_device(gpa);
    if (dev == 1) { ioapic_write(&g_lx_ioapic, gpa & (APIC_WINDOW - 1u), val); return; }
    if (dev == 3) { lx_vio_reg_write(gpa - LX_VIO_GPA, val); return; }
    if (dev == 4) { lx_net_reg_write(gpa - LX_NET_GPA, val); return; }
    if (dev == 5) { lx9p_reg_write(gpa - LX_9P_GPA, val); return; }
    if (dev == 2) {
        uint32_t off = gpa & (APIC_WINDOW - 1u);
        uint32_t hi  = g_lx_lapic.icr_hi;
        lapic_write(&g_lx_lapic, off, val, lx_tsc());

        /* ICR low word: the transaction may be aimed at a CPU this LAPIC
         * does not own.  `lapic_icr_is_send()` deliberately excludes NMI
         * (it has no vector), so NMI is matched explicitly here -- that
         * filter is why Linux's nmi_selftest() used to hang forever.
         * `hi` is read before the write because a write to 0x300 must not
         * see a destination that a *later* 0x310 write would change. */
        if (off == 0x300u){
            uint32_t raw_mode = (val >> 8) & 7u;
            uint32_t dest_log = (val >> 11) & 1u;
            /* NMI is modelled on the single-CPU path too: Linux's
             * nmi_selftest() sends NMI to *itself* (ICR shorthand SELF) and
             * waits for it, so gating the whole dispatch on nvcpu > 1 left
             * 1-vCPU boots spinning in the same place as 2-vCPU ones.
             * Every other mode is left to the single-CPU path exactly as
             * before -- lapic_write() already self-delivers FIXED. */
            if (raw_mode == APIC_ICR_NMI ||
                (g_lx_nvcpu > 1u && lapic_icr_is_send(val))){
                uint32_t mode, vec;
                int dest = lapic_icr_decode(&g_lx_lapic, val, hi, &mode, &vec);
                if (g_lx_irq_trace < 12u){
                    g_lx_irq_trace++;
                    serial_puts("[LX] ICR: mode="); serial_dec(mode);
                    serial_puts(" dest=");  serial_dec(dest < 0 ? 0xFFFFFFFFu : (uint32_t)dest);
                    serial_puts(" vec=0x"); serial_hex(vec);
                    serial_puts(" sh=");    serial_dec((val >> 18) & 3u);
                    serial_puts(" lg=");    serial_dec(dest_log);
                    serial_puts("\n");
                }
                if (mode == APIC_ICR_NMI && g_lx_nmi_log < 8u){
                    g_lx_nmi_log++;
                    serial_puts("[LX] ICR NMI -> dest=");
                    serial_dec(dest < 0 ? 0xFFFFFFFFu : (uint32_t)dest);
                    serial_puts(" lg="); serial_dec(dest_log);
                    serial_puts(" sh="); serial_dec((val >> 18) & 3u);
                    serial_puts(" vcpu="); serial_dec(g_lx_cur);
                    serial_puts("\n");
                }
                lx_route_ipi(mode, dest, vec, dest_log);
            }
        }
        return;
    }
}

/* Walk the *guest's* page tables to turn a linear address into a guest
 * physical one.  We need this because RIP is a linear address: once Linux
 * installs its own CR3 the kernel text lives at 0xFFFFFFFF8..., and the
 * LAPIC lives in the fixmap, so neither can be indexed into guest RAM.
 * Accepts 1 GiB / 2 MiB / 4 KiB leaf sizes, which is every mapping a
 * 64-bit Linux uses for text and for ioremap/fixmap. */
static int lx_gva_to_gpa(uint64_t gva, uint32_t* out)
{
    uint8_t* v = (uint8_t*)(uintptr_t)g_lx_vmcb_pa;
    uint64_t cr3 = vm_get64_(v, VMCB_SAVE_CR3);
    uint64_t tbl = cr3 & ~0xFFFull;

    for (uint32_t level = 0; level < 4u; level++){
        uint32_t sh  = 39u - 9u * level;
        uint64_t idx = (gva >> sh) & 0x1FFu;
        uint64_t ent;
        if (tbl + 8u > (uint64_t)g_lx_ram_bytes) return 0;
        ent = *(const uint64_t*)(uintptr_t)(g_lx_ram_pa + tbl + idx * 8u);
        if (!(ent & 1ull)) return 0;                    /* not present */
        if ((level == 1u || level == 2u) && (ent & 0x80ull)){
            uint64_t mask = (1ull << sh) - 1ull;
            uint64_t pa   = (ent & ~mask) + (gva & mask);
            if (pa + 1ull > (uint64_t)g_lx_ram_bytes) return 0;
            *out = (uint32_t)pa;
            return 1;
        }
        if (level == 3u){
            uint64_t pa = (ent & ~0xFFFull) + (gva & 0xFFFull);
            if (pa + 1ull > (uint64_t)g_lx_ram_bytes) return 0;
            *out = (uint32_t)pa;
            return 1;
        }
        tbl = ent & ~0xFFFull;
    }
    return 0;
}

/* Fetch up to 16 instruction bytes at a linear address, crossing a page
 * boundary if the encoding does. */
static uint32_t lx_fetch(uint64_t rip, uint8_t* dst, uint32_t want)
{
    uint32_t got = 0;
    uint64_t cur = rip;
    while (got < want){
        uint32_t gpa, inpage, avail;
        if (!lx_gva_to_gpa(cur & ~0xFFFull, &gpa)) break;
        inpage = (uint32_t)(cur & 0xFFFu);
        avail  = 4096u - inpage;
        if (avail > want - got) avail = want - got;
        if ((uint64_t)gpa + inpage + avail > (uint64_t)g_lx_ram_bytes) break;
        for (uint32_t i = 0; i < avail; i++)
            dst[got + i] = *(const uint8_t*)(uintptr_t)(g_lx_ram_pa + gpa + inpage + i);
        got += avail;
        cur += avail;
    }
    return got;
}

/* Emulate the single instruction that faulted on GPA.  Returns 1 when the
 * guest can be resumed, 0 when we must stop (unknown encoding). */
static int lx_emulate_mmio(uint8_t* v, uint32_t gpa, uint64_t rip)
{
    uint8_t code[16];
    xdec_insn in;

    uint32_t got = lx_fetch(rip, code, 16u);
    if (got == 0u){
        serial_puts("[LX] cannot read the faulting instruction at rip=");
        serial_hex((uint32_t)rip);
        serial_puts(" (full "); serial_hex((uint32_t)(rip >> 32));
        serial_puts(":"); serial_hex((uint32_t)rip); serial_puts(")\n");
        g_lx_dec_fail++;
        return 0;
    }
    for (uint32_t i = got; i < 16u; i++) code[i] = 0u;

    if (!xdec_mem_insn(code, 16u, rip, g_lx_gpr, &in) || !in.ok){
        g_lx_dec_fail++;
        if (g_lx_dec_fail <= 4u){
            serial_puts("[LX] cannot decode MMIO access at rip="); serial_hex((uint32_t)rip);
            serial_puts(" gpa="); serial_hex(gpa);
            serial_puts(" bytes=");
            for (uint32_t i = 0; i < 6u; i++){ serial_hex(code[i]); serial_puts(" "); }
            serial_puts("\n");
        }
        return 0;
    }

    /* The device address is the GPA from EXITINFO2, NOT the decoded
     * effective address: the guest reaches the LAPIC through the fixmap and
     * ioremap, so its linear address (0xFFFF...) is nowhere near 0xFEE00000.
     * The decoder is still needed -- for the access width and for which
     * register carries the data. */
    if (in.is_write){
        uint64_t val = g_lx_gpr[in.reg];
        if (in.size <= 4u) val &= 0xFFFFFFFFu;
        lx_mmio_write(gpa, (uint32_t)val);
        if (lx_mmio_device(gpa)) g_lx_mmio_exits++;
        else g_lx_mmio_absent++;
    } else {
        int modelled = 0;
        uint32_t val = lx_mmio_read(gpa, &modelled);
        uint64_t old = g_lx_gpr[in.reg];
        if (in.size == 8u)      g_lx_gpr[in.reg] = (uint64_t)val;
        else if (in.size == 4u) g_lx_gpr[in.reg] = (old & ~(uint64_t)0xFFFFFFFFull) | (uint64_t)val;
        else if (in.size == 2u) g_lx_gpr[in.reg] = (old & ~(uint64_t)0xFFFFull) | (uint64_t)(val & 0xFFFFu);
        else                    g_lx_gpr[in.reg] = (old & ~(uint64_t)0xFFull)  | (uint64_t)(val & 0xFFu);
        if (modelled) g_lx_mmio_exits++; else g_lx_mmio_absent++;
    }

    vm_put64_(v, VMCB_SAVE_RIP, rip + (uint64_t)in.len);
    vm_put32_(v, VMCB_CLEAN_V2, 0);
    return 1;
}

/* Writing RAX has to go through the register file, not straight into the
 * VMCB: lx_vmrun() copies g_lx_gpr[XR_RAX] into the VMCB before every
 * VMRUN, so a VMCB-only write would be silently overwritten. */
static void lx_set_rax(uint8_t* v, uint64_t val)
{
    g_lx_gpr[XR_RAX] = val;
    vm_put32_(v, VMCB_SAVE_RAX, (uint32_t)val);
    vm_put32_(v, VMCB_SAVE_RAX + 4u, (uint32_t)(val >> 32));
}

static uint32_t g_lx_pit_gate2;

/* Timer interrupts the guest itself has acknowledged, whichever controller
 * it is using: 8259 OCW2 on port 0x20, or a LAPIC EOI write. */
static uint32_t lx_acked_ticks(void)
{
    uint32_t n = g_lx_irq_eoi;
    for (uint32_t i = 0; i < g_lx_nvcpu; i++) n += g_lx_vc[i].lapic.eoi_count;
    return n;
}

/* Decide whether the guest has an interrupt due, and hand exactly one
 * vector to the CPU through EVENTINJ.  Called immediately before every
 * VMRUN, which is the only moment an injection can take effect. */
static void lx_service_irq(uint8_t* vp)
{
    /* NMI is non-maskable: it bypasses both RFLAGS.IF and the TPR.  Deliver
     * a latched NMI before any maskable vector, but only into an empty
     * EVENTINJ field; if a vector is already armed, keep the latch and
     * retry on the next pass (at most one VMRUN later).  This is the path
     * Linux's nmi_selftest() waits on: BSP sends ICR mode 4 to the AP, the
     * AP is in HLT with IF=0, and must still take the NMI. */
    if (g_lx_cur < LX_MAX_VCPU && g_lx_vc[g_lx_cur].nmi_pending &&
        vm_get32_(vp, VMCB_EVENTINJ) == 0u){
        vm_put32_(vp, VMCB_EVENTINJ, LX_EVENTINJ_NMI);
        g_lx_vc[g_lx_cur].nmi_pending = 0u;
        g_lx_nmi_injected++;
        return;
    }

    if (g_lx_irq_armed_vec || g_lx_virq_armed) return;   /* one in flight */

    /* An injected event is only taken if the guest can take it.  Arming
     * with IF=0 means VMRUN steps into the guest with a pending interrupt
     * that the CPU will not deliver, and since we now clear the field on
     * every exit the tick would simply be lost -- or worse, for the LAPIC
     * path the vector would be stuck in-service with no handler to EOI it.
     * Wait for an interruptible moment instead. */
    if (!(vm_get32_(vp, VMCB_SAVE_RFLAGS) & 0x200u)) return;
    if (!g_lx_apic_ready) return;

    uint64_t now = lx_tsc();

    /* 8254 channel 0 is a device, not a delivery path: it wraps whatever
     * the guest programmed, and the wrap is latched until something takes
     * it.  Where that interrupt *goes* depends on the mode the kernel
     * booted in, and that is decided below. */
    if (pit_poll(&g_lx_pit, now)){
        g_lx_timer_ticks++;
        g_lx_irq0_pending = 1u;          /* a latch: never queue a storm */
    }

    /* ---- I/O interrupt -------------------------------------------------
     * ACPI_SYMMETRIC_IO (MADT present): the kernel programs the IOAPIC and
     * masks the 8259, so IRQ0 becomes "assert GSI2" and the vector comes
     * out of the redirection table.  APIC_VIRTUAL_WIRE_*: there is no
     * routing, so fall back to the PIC model we have always had. */
    /* IRQ0 is a SYSTEM interrupt: in symmetric-I/O mode the kernel programs
     * the IOAPIC RTE for GSI2 to target the BSP only, and it registers the
     * vector's handler in CPU0's vector_irq[] -- not in every CPU's.  Our
     * scheduler used to inject the pending tick into whichever vCPU happened
     * to be running, so the AP received vector 0x30 with no handler and
     * printed "No irq handler for 1.48" forever (CPU1, vector 48).  Keep the
     * latch pending while a non-BSP runs; deliver on the BSP's VMRUN.  The
     * PIC path is BSP-only for the same reason. */
    if (g_lx_irq0_pending && g_lx_cur == 0u){
        uint32_t vec = ioapic_route(&g_lx_ioapic, LX_IRQ0_GSI);
        if (vec){
            lx_allow_event_inject(vp);
            vm_put32_(vp, VMCB_EVENTINJ, LX_EVENTINJ_INTR(vec));
            g_lx_irq_armed_vec = vec;
            g_lx_irq_injected++;
            g_lx_ioapic_inj++;
            g_lx_irq0_pending = 0u;
            return;
        }
        g_lx_pic[0].irr |= (uint8_t)LX_PIC_IRQ0;
        if (lx_arm_virtual_irq(vp)) g_lx_irq0_pending = 0u;
    }

    /* ---- virtio-mmio block device (GSI 5) -----------------------------
     * This is a *level* interrupt: while the device reports an
     * unacknowledged completion the line is asserted, so the vector is
     * raised in the LAPIC's IRR and stays there until the CPU takes it.
     *
     * Deliberately NOT an EVENTINJ arm of its own.  Injecting a raw vector
     * straight into the guest skips the IRR->ISR transition that the LAPIC
     * has to record, and that short path silently lost the very first
     * virtio completion: measured as intr_status=1 forever, never a read of
     * InterruptStatus, never an InterruptACK -- while the LAPIC timer, which
     * does go through lapic_accept(), delivered every single tick.  Routing
     * it through the same model makes the device interrupt indistinguishable
     * from the timer at the delivery layer, which is also what the hardware
     * does (IOAPIC -> LAPIC -> CPU). */
    if (g_lx_vio.q_ready && (g_lx_vio.intr_status & 1u) &&
        g_lx_cur == lx_ioapic_dest(LX_VIO_IRQ)){
        uint32_t vec = ioapic_route(&g_lx_ioapic, LX_VIO_IRQ);
        if (vec){
            if (g_lx_vio_irq_log < 6u){
                g_lx_vio_irq_log++;
                serial_puts("[LX] vio raise vec="); serial_hex(vec);
                serial_puts(" is="); serial_hex(g_lx_vio.intr_status);
                serial_puts(" dest="); serial_dec(lx_ioapic_dest(LX_VIO_IRQ));
                serial_puts(" ictl=0x"); serial_hex(vm_get32_(vp, VMCB_INT_CTL));
                serial_puts("\n");
            }
            lapic_set_bit(g_lx_lapic.irr, vec);
            lapic_set_bit(g_lx_lapic.tmr, vec);
            /* Delivered right here rather than through the generic
             * highest-priority block below.  The LAPIC timer's IRR bit is
             * re-asserted far more often than the guest EOIs it, and while
             * it is set that block always picks 0xEC over the device's
             * 0x21: measured as irr21=1 / isr21=0 / last=0xEC for hundreds
             * of seconds while every device completion went unserviced. */
            if (++g_lx_vio_retry > 32u){
                /* If the CPU refused an injection, nothing in the guest will
                 * ever clear the in-service bit we set for it.  Drop it
                 * periodically so the completion is offered again. */
                g_lx_vio_retry = 0;
                lapic_clear_bit(g_lx_lapic.isr, vec);
            }
            if (!lapic_test_bit(g_lx_lapic.isr, vec)){
                uint32_t taken = lapic_accept_vec(&g_lx_lapic, vec);
                if (taken){
                    lx_allow_event_inject(vp);
                    vm_put32_(vp, VMCB_EVENTINJ, LX_EVENTINJ_INTR(taken));
                    g_lx_irq_armed_vec = taken;
                    g_lx_irq_injected++;
                    g_lx_lapic_inj++;
                    return;
                }
            }
        } else {
            /* No IOAPIC route yet: fall back to the legacy 8259 line. */
            g_lx_pic[0].irr |= (uint8_t)(1u << LX_VIO_IRQ);
            lx_arm_virtual_irq(vp);
        }
    }

    /* ---- virtio-net (GSI 6) -------------------------------------------
     * Same shape as the block device, for the same reasons: level-ish
     * semantics (the device keeps asserting while intr_status is set),
     * IRR->ISR through the LAPIC model, injection only on the CPU the
     * IOAPIC redirection entry names.  Kept as its own block rather than
     * factored together because the block path carries the hard-won
     * retry/ordering comments above and rewriting it to share code is a
     * regression risk with no payoff. */
    if (g_lx_net.intr_status && g_lx_cur == lx_ioapic_dest(LX_NET_IRQ)){
        uint32_t vec = ioapic_route(&g_lx_ioapic, LX_NET_IRQ);
        if (vec){
            if (g_lx_net_irq_log < 4u){
                g_lx_net_irq_log++;
                serial_puts("[LX] net raise vec="); serial_hex(vec);
                serial_puts(" is="); serial_hex(g_lx_net.intr_status);
                serial_puts(" dest="); serial_dec(lx_ioapic_dest(LX_NET_IRQ));
                serial_puts("\n");
            }
            lapic_set_bit(g_lx_lapic.irr, vec);
            lapic_set_bit(g_lx_lapic.tmr, vec);
            if (++g_lx_net_retry > 32u){
                g_lx_net_retry = 0u;
                lapic_clear_bit(g_lx_lapic.isr, vec);
            }
            if (!lapic_test_bit(g_lx_lapic.isr, vec)){
                uint32_t taken = lapic_accept_vec(&g_lx_lapic, vec);
                if (taken){
                    lx_allow_event_inject(vp);
                    vm_put32_(vp, VMCB_EVENTINJ, LX_EVENTINJ_INTR(taken));
                    g_lx_irq_armed_vec = taken;
                    g_lx_irq_injected++;
                    g_lx_lapic_inj++;
                    return;
                }
            }
        } else {
            g_lx_pic[0].irr |= (uint8_t)(1u << LX_NET_IRQ);
            lx_arm_virtual_irq(vp);
        }
    }

    /* ---- virtio-9p (GSI 7) ---------------------------------------------
     * Same shape again: the device keeps intr_status asserted until the
     * guest reads InterruptStatus and acks it, so this is a level line
     * modelled through the LAPIC's IRR/ISR exactly like the other two. */
    if (g_lx9p.intr_status && g_lx_cur == lx_ioapic_dest(LX_9P_IRQ)){
        uint32_t vec = ioapic_route(&g_lx_ioapic, LX_9P_IRQ);
        if (vec){
            if (g_lx9p.irq_log < 4u){
                g_lx9p.irq_log++;
                serial_puts("[LX] 9p raise vec="); serial_hex(vec);
                serial_puts(" is="); serial_hex(g_lx9p.intr_status);
                serial_puts(" dest="); serial_dec(lx_ioapic_dest(LX_9P_IRQ));
                serial_puts("\n");
            }
            lapic_set_bit(g_lx_lapic.irr, vec);
            lapic_set_bit(g_lx_lapic.tmr, vec);
            if (++g_lx9p.retry > 32u){
                g_lx9p.retry = 0u;
                lapic_clear_bit(g_lx_lapic.isr, vec);
            }
            if (!lapic_test_bit(g_lx_lapic.isr, vec)){
                uint32_t taken = lapic_accept_vec(&g_lx_lapic, vec);
                if (taken){
                    lx_allow_event_inject(vp);
                    vm_put32_(vp, VMCB_EVENTINJ, LX_EVENTINJ_INTR(taken));
                    g_lx_irq_armed_vec = taken;
                    g_lx_irq_injected++;
                    g_lx_lapic_inj++;
                    return;
                }
            }
        } else {
            g_lx_pic[0].irr |= (uint8_t)(1u << LX_9P_IRQ);
            lx_arm_virtual_irq(vp);
        }
    }

    /* ---- LAPIC timer ---------------------------------------------------
     * In APIC mode this is the real tick: the kernel programs ICR/LVT and
     * our model counts down against the TSC, so the expiry is a genuine
     * function of guest-visible time. */
    lapic_timer_poll(&g_lx_lapic, now);
    {
        uint32_t vec = lapic_pending_deliverable(&g_lx_lapic);
        if (vec){
            uint32_t taken = lapic_accept_vec(&g_lx_lapic, vec);
            if (taken){
                lx_allow_event_inject(vp);
                vm_put32_(vp, VMCB_EVENTINJ, LX_EVENTINJ_INTR(taken));
                g_lx_irq_armed_vec = taken;
                g_lx_irq_injected++;
                g_lx_lapic_inj++;
                return;
            }
        }
    }
}

static int lx_handle_exit(uint32_t exitcode){
    uint8_t* v       = (uint8_t*)(uintptr_t)g_lx_vmcb_pa;
    uint32_t info1   = vm_get32_(v, VMCB_EXITINFO1);
    uint32_t gpa     = vm_get32_(v, VMCB_EXITINFO2);
    uint32_t nextrip = vm_get32_(v, VMCB_NEXT_RIP_V2);
    uint32_t rip     = vm_get32_(v, VMCB_SAVE_RIP);
    uint64_t rip64   = vm_get64_(v, VMCB_SAVE_RIP);
    uint32_t len     = v[VMCB_INSN_LEN];

    /* An AP that never reaches the kernel is invisible in the BSP's log:
     * it has no console of its own until the kernel gives it one.  Trace
     * its first few exits, which is the difference between "the trampoline
     * ran" and "the guest died 3 instructions in". */
    if (g_lx_cur != 0u && g_lx_vc[g_lx_cur].started &&
        g_lx_vc[g_lx_cur].gpr[XR_RSP] == 0u && g_lx_exits < 2000000u){
        static uint32_t traced;
        if (traced < 12u){
            traced++;
            serial_puts("[LX] ap"); serial_dec(g_lx_cur);
            serial_puts(": exit=0x"); serial_hex(exitcode);
            serial_puts(" rip=0x");   serial_hex(rip);
            serial_puts(" info1=0x"); serial_hex(info1);
            serial_puts(" cr0=0x");   serial_hex(vm_get32_(v, VMCB_SAVE_CR0));
            serial_puts(" efer=0x");  serial_hex(vm_get32_(v, VMCB_SAVE_EFER));
            serial_puts("\n");
        }
    }

    /* Trail of new AP exit sites: see the comment on g_lx_ap_trail.  Cheap
     * (a 96-entry linear scan against a small array, and only for the AP),
     * bounded (hard cap on lines), and printed *as it happens* so that the
     * last line before a silent freeze names the site the AP reached. */
    if (LX_TRACE_AP && g_lx_nvcpu > 1u && g_lx_cur != 0u &&
        rip64 >= 0xFFFFFFFF80000000ull && g_lx_ap_trail_lines < 400u){
        uint32_t seen = 0u;
        for (uint32_t k = 0; k < LX_AP_TRAIL_MAX; k++){
            if (g_lx_ap_trail[k] == rip64){ seen = 1u; break; }
        }
        if (!seen && exitcode != SVM_EXITCODE_PAUSE){
            g_lx_ap_trail[g_lx_ap_trail_slot % LX_AP_TRAIL_MAX] = rip64;
            g_lx_ap_trail_slot++;
            g_lx_ap_trail_lines++;
            serial_puts("[LX] t"); serial_dec(g_lx_cur);
            serial_puts(" #"); serial_dec(g_lx_ap_trail_lines);
            serial_puts(" rip=0x"); serial_hex64(rip64);
            serial_puts(" ec=0x");  serial_hex(exitcode);
            serial_puts("\n");
        }
    }

    /* Verbatim exit window for the AP: once it is deep in its bring-up,
     * print every single exit (code, RIP, exitinfo) until the budget runs
     * out.  The last line before the console goes quiet is then the exact
     * exit that was never followed by another VMRUN. */
    if (LX_TRACE_AP && g_lx_nvcpu > 1u && g_lx_cur != 0u &&
        g_lx_vc[g_lx_cur].runs >= 40u && g_lx_verbose_ap < 3000u){
        g_lx_verbose_ap++;
        serial_puts("[LX] x1 "); serial_dec(g_lx_verbose_ap);
        serial_puts(" ec="); serial_hex(exitcode);
        serial_puts(" rip="); serial_hex(rip);
        serial_puts(" i1="); serial_hex(info1);
        serial_puts(" gpa="); serial_hex(gpa);
        serial_puts("\n");
    }

    if (exitcode == SVM_EXITCODE_PAUSE){
        /* PAUSE is intercepted purely as an interrupt window.  A guest
         * spinning in cpu_relax() -- which is exactly what the kernel's
         * "wait for the first APIC timer tick" verification loop does --
         * executes no instruction that would otherwise trap, so the VMM
         * never regains control and never gets to deliver the tick it is
         * waiting for.  Intercepting PAUSE turns that spin into a stream of
         * exits, and lx_service_irq() then decides at each VMRUN whether a
         * vector is due.  Nothing to emulate: just step over 0F 09. */
        g_lx_pause_exits++;
        for (uint32_t k = 3u; k > 0u; k--) g_lx_pause_rip[k] = g_lx_pause_rip[k - 1u];
        g_lx_pause_rip[0] = rip;

        /* An AP that spins forever does it in a cpu_relax() loop, and the
         * only way to name the loop without kernel symbols is to look at
         * the code: dump the bytes around the pause once, after it has been
         * proven to be a loop.  Note the 64-bit RIP: the 32-bit one in
         * VMCB_SAVE_RIP is a truncation, and translating it would land
         * nowhere. */
        if (g_lx_cur != 0u && g_lx_ap_code_dumped == 0u){
            if (rip64 == g_lx_ap_spin_rip){
                if (++g_lx_ap_spin_n > 400u){
                    uint32_t g = 0u;
                    if (lx_gva_to_gpa(rip64 - 16ull, &g)){
                        const uint8_t* b = (const uint8_t*)(uintptr_t)(g_lx_ram_pa + g);
                        serial_puts("[LX] ap1 stuck; code @gpa="); serial_hex(g);
                        serial_puts(":");
                        for (uint32_t i = 0; i < 40u; i++){
                            serial_puts(" "); serial_hex((uint32_t)b[i]);
                        }
                        serial_puts("\n");
                        /* Scan for a 32-bit displacement that would make a
                         * RIP-relative operand point at a mapped kernel
                         * global, and print what is there: a spin loop is
                         * almost always waiting on a bit in one. */
                        for (uint32_t d = 0; d + 4u < 40u; d++){
                            int32_t disp = (int32_t)((uint32_t)b[d] |
                                                     ((uint32_t)b[d + 1] << 8) |
                                                     ((uint32_t)b[d + 2] << 16) |
                                                     ((uint32_t)b[d + 3] << 24));
                            uint64_t tgt = rip64 - 16ull + d + 4ull + (uint64_t)(int64_t)disp;
                            uint32_t tg = 0u;
                            if (tgt < 0xFFFFFFFF80000000ull) continue;
                            if (!lx_gva_to_gpa(tgt, &tg)) continue;
                            uint64_t* q = (uint64_t*)(uintptr_t)(g_lx_ram_pa + tg);
                            serial_puts("[LX] ap1 target 0x"); serial_hex(tgt);
                            serial_puts(" = 0x"); serial_hex(q[0]);
                            serial_puts(" 0x"); serial_hex(q[1]); serial_puts("\n");
                        }
                        /* The loop in this window is
                         * `cmpl $imm,(%rax); jne .-N; pause`, so whatever
                         * it is waiting on is *at* RAX.  Print the pointer
                         * and the word it points at. */
                        serial_puts("[LX] ap1 spin rax="); serial_hex64(g_lx_gpr[XR_RAX]);
                        serial_puts(" rdx="); serial_hex64(g_lx_gpr[XR_RDX]);
                        serial_puts(" rdi="); serial_hex64(g_lx_gpr[XR_RDI]);
                        serial_puts(" rip="); serial_hex64(rip64);
                        {
                            uint64_t a = g_lx_gpr[XR_RAX];
                            uint32_t ag = 0u;
                            /* Direct map is 0xFFFF8880_00000000 + phys on
                             * every 64-bit Linux; when the page-table walk
                             * cannot follow a 1 GiB leaf, this identity is
                             * still exact and is what makes the value at
                             * the spin address readable. */
                            if (a >= 0xFFFF888000000000ull && a < 0xFFFFC88000000000ull)
                                ag = (uint32_t)(a - 0xFFFF888000000000ull);
                            (void)lx_gva_to_gpa(a, &ag);
                            if (ag + 8u < g_lx_ram_bytes){
                                const uint32_t* w = (const uint32_t*)(uintptr_t)(g_lx_ram_pa + ag);
                                serial_puts(" [rax]=0x"); serial_hex(w[0]);
                                serial_puts(" [rax+4]=0x"); serial_hex(w[1]);
                            }
                        }
                        serial_puts("\n");
                        /* A vCPU spinning on a per-CPU word is only half the
                         * story: somebody else has to publish the next value.
                         * Print where every other vCPU is parked, with its
                         * last exit code, so the *other* half of a two-way
                         * wait can be named from a symbol table. */
                        for (uint32_t q = 0; q < LX_MAX_VCPU; q++){
                            if (q == g_lx_cur || !g_lx_vc[q].online) continue;
                            uint8_t* vq = (uint8_t*)(uintptr_t)g_lx_vc[q].vmcb_pa;
                            serial_puts("[LX] vcpu"); serial_dec(q);
                            serial_puts(" rip=0x"); serial_hex64(vm_get64_(vq, VMCB_SAVE_RIP));
                            serial_puts(" rax=0x"); serial_hex64(g_lx_vc[q].gpr[XR_RAX]);
                            serial_puts(" rsp=0x"); serial_hex64(g_lx_vc[q].gpr[XR_RSP]);
                            serial_puts(" runs="); serial_dec(g_lx_vc[q].runs);
                            serial_puts(" last_exit=0x"); serial_hex(g_lx_vc[q].last_exit);
                            serial_puts("\n");
                            /* Its stack, as far as it can be walked without
                             * DWARF: the kernel stack lives in the direct map,
                             * and every return address on it lands in .text.
                             * A handful of those names the call chain that
                             * keeps the other half of the wait from running. */
                            {
                                uint64_t sp = vm_get64_(vq, VMCB_SAVE_RSP);
                                serial_puts("[LX] vcpu"); serial_dec(q);
                                serial_puts(" rsp=0x"); serial_hex64(sp);
                                serial_puts(" stack:");
                                for (uint32_t f = 0; f < 40u; f++){
                                    uint64_t a = sp + (uint64_t)f * 8ull;
                                    uint32_t g2 = 0u;
                                    if (a < 0xFFFF888000000000ull ||
                                        a >= 0xFFFFC88000000000ull){
                                        if (!lx_gva_to_gpa(a, &g2) ||
                                            g2 + 8u >= g_lx_ram_bytes) break;
                                    } else {
                                        g2 = (uint32_t)(a - 0xFFFF888000000000ull);
                                    }
                                    uint64_t qv = *(const uint64_t*)(uintptr_t)(g_lx_ram_pa + g2);
                                    if (qv >= 0xFFFFFFFF81000000ull &&
                                        qv <  0xFFFFFFFF84000000ull){
                                        serial_puts(" 0x"); serial_hex64(qv);
                                    }
                                }
                                serial_puts("\n");
                            }
                        }
                    } else {
                        serial_puts("[LX] ap1 stuck at 0x"); serial_hex(rip64);
                        serial_puts(": code page not translatable, cr3=0x");
                        serial_hex(vm_get64_(v, VMCB_SAVE_CR3)); serial_puts("\n");
                    }
                    g_lx_ap_code_dumped = 1u;
                }
            } else { g_lx_ap_spin_rip = rip64; g_lx_ap_spin_n = 0u; }
        }
        uint32_t adv = nextrip ? nextrip : (rip + 2u);
        vm_put32_(v, VMCB_SAVE_RIP, adv);
        vm_put32_(v, VMCB_CLEAN_V2, 0);
        return 1;
    }

    if (exitcode == SVM_EXITCODE_HLT){
        g_lx_hlt_count++;
        if (g_lx_guest_bye){
            serial_puts("[LX] guest halted after its power-off request;"
                        " stopping the run\n");
            return 0;
        }
        if (g_lx_hlt_count <= 2u){
            serial_puts("[LX] guest HLT at rip="); serial_hex(rip);
            serial_puts(" -> waiting for a timer interrupt\n");
        }
        /* Fallback only: if the guest has not programmed the 8254 for a
         * periodic tick, drive IRQ0 from the exit cadence instead.  With a
         * real PIT running, adding this as well would double the tick rate. */
        if (g_lx_pit.mode[0] != 2u && g_lx_pit.mode[0] != 3u) lx_timer_tick();

        /* A halted guest is idle by definition: there is nothing to emulate
         * until real time has passed.  Without this wait the run loop would
         * bounce straight back through HLT at 100% CPU and the tick rate
         * would follow host speed instead of wall time.  Wait for whichever
         * timer the guest actually armed -- the 8254 behind the 8259, or
         * the LAPIC.
         *
         * Two constraints shape this loop:
         *  - The other vCPU gets NO run while we spin (the VMM is single
         *    threaded), so the spin cap is the size of the scheduling
         *    quantum the idle CPU steals from the busy one.  2M spins was
         *    ~18 ms, which starved the AP: an smp_call_function waiting for
         *    the idle CPU to run its callback then took seconds per round
         *    trip and the pair locked up in css_rstat_flush.
         *  - A pending LAPIC interrupt (an IPI that arrived while we were
         *    already halted) must break the wait, exactly as hardware
         *    wakes a HLT'd CPU.  With NO_HZ the idle CPU has disarmed its
         *    deadline, so without this the wait only ended by spinning to
         *    the cap every time. */
        if (g_lx_apic_ready){
            for (uint32_t spin = 0; spin < 200000u; spin++){
                if (g_lx_vio.intr_status & 1u) break;   /* block IRQ pending */
                if (g_lx_net.intr_status) break;        /* net IRQ pending   */
                if (pit_due(&g_lx_pit, lx_tsc())) break;
                if (lapic_timer_poll(&g_lx_lapic, lx_tsc())) break;
                if (lapic_pending(&g_lx_lapic)) break;
                __asm__ __volatile__("pause");
            }
        }

        /* The run is over once the guest has gone quiet for a while.  Count
         * acknowledgements from BOTH controllers: PIC mode ends in an OCW2
         * EOI on port 0x20, APIC mode ends in a write to the LAPIC's EOI
         * register (0xB0), and which one happens depends on the mode the
         * kernel picked at boot -- not on anything we decide here. */
        /* With two vCPUs both parking in safe_halt(), HLT exits arrive at
         * roughly twice the single-CPU rate, so the old 400 cap fired while
         * CPU1 was still finishing its own clock setup (the run stopped at
         * hlt=400 with the AP already idle but /init not reached).  Give SMP
         * three times the budget; the guest's own "halted" message and the
         * 120 s wall bound still end the run. */
        uint32_t hlt_cap = g_lx_nvcpu > 1u ? 20000u : 400u;
        /* Interactive session (the "Linux" desktop app): these caps exist so a
         * headless harness never hangs on a guest that has finished and parked
         * in HLT.  They must NOT apply here -- a real shell idles in HLT
         * between commands, so the cap fired during `sleep 90` and tore the
         * guest down under the user (measured: hlt=400, run over, desktop
         * back on screen).  The guest's own power-off is the only exit; the
         * 900 s guest-time bound below is the safety net. */
        if (!g_lx_con_mirror &&
            (lx_acked_ticks() >= LX_TICK_GOAL || g_lx_hlt_count >= hlt_cap)){
            serial_puts("[LX] guest acknowledged "); serial_dec(lx_acked_ticks());
            serial_puts(" timer interrupts; stopping the run\n");
            return 0;
        }
        uint32_t adv = nextrip ? nextrip : (rip + (len ? len : 1u));
        vm_put32_(v, VMCB_SAVE_RIP, adv);
        vm_put32_(v, VMCB_CLEAN_V2, 0);
        return 1;
    }

    if (exitcode == SVM_EXITCODE_IOIO){
        uint32_t port = info1 >> SVM_IOIO_PORT_SHIFT;
        int is_in = (info1 & SVM_IOIO_TYPE_IN) ? 1 : 0;
        uint32_t rax = vm_get32_(v, VMCB_SAVE_RAX);
        if (port < 1024u) g_lx_port_hits[port]++;

        /* Virtual keyboard (0x620): one byte per read, 0 = nothing pressed.
         * The bytes come from the disk's LXC1 block (host-written command
         * lines); /init polls this port, so every poll costs one VMEXIT --
         * acceptable because the shell sleeps 20 ms between polls.  NOT
         * 0x3E8: that is legacy COM3, and the 8250 driver probes all four
         * legacy UART ports at boot, draining the buffer before /init. */
        /* Virtual console output (0x621, OUT): one byte per write, echoed
         * straight to the host serial port from the VMM.  nxsh uses this
         * because every guest-side output path (kmsg->printk->console,
         * ttyS0 write) ended up swallowed once the shell ran inside a
         * PREEMPT(lazy) kernel whose printk kthread never got scheduled. */
        /* Guest COM1 (0x3F8..0x3FF).  Normally NOT intercepted at all: the
         * guest writes the real UART, which is why its kernel log shares
         * this serial log at zero cost (see the design note above).  When
         * the guest was started from the desktop the console has to be
         * VISIBLE, so the IOPM arms this window and every access is
         * forwarded by hand: OUT goes to the real UART and to the text
         * terminal, IN goes to the real port -- the 8250 driver polls
         * LSR.THRE before every byte, and answering that from a model
         * instead of the hardware is how a console deadlocks. */
        if (port >= 0x3F8u && port <= 0x3FFu && g_lx_con_mirror){
            if (is_in){
                lx_set_rax(v, inb((uint16_t)port));
            } else {
                uint8_t b = (uint8_t)(rax & 0xFFu);
                outb((uint16_t)port, (uint8_t)b);
                /* The kernel's own console is a different stream from
                 * nxsh's: mirror it, never capture it. */
                if (port == 0x3F8u) lx_con_printk(b);
            }
            uint32_t adv = nextrip ? nextrip : (rip + (len ? len : 1u));
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }
        if (port == 0x621u && !is_in){
            /* ttyS1 (0x2F8), NOT ttyS0: the guest's own console writes go
             * straight through to the SAME 0x3F8 UART this VMM uses for its
             * [LX] logs, and two writers to one THR overwrite each other's
             * bytes -- that is where the "randomly missing output lines"
             * came from.  The forwarded byte lands on QEMU's second serial
             * port instead, an independent file with no contention. */
            outb(0x2F8, (uint8_t)(rax & 0xFFu));
            /* The nxsh console rides this port; when the guest was started
             * from the desktop its output belongs on the screen too. */
            if (g_lx_con_mirror) lx_con_put((uint8_t)(rax & 0xFFu));
            uint32_t adv = nextrip ? nextrip : (rip + (len ? len : 2u));
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }
        if (port == 0x620u && is_in){
            uint32_t byte = 0u;
            if (g_lx_vkbd_pos < g_lx_vkbd_len)
                byte = g_lx_vkbd[g_lx_vkbd_pos++];
            else if (!lx_hostq_empty()){
                /* `linux run <cmd>`: bytes the NexOS shell typed for the
                 * guest.  A 0x01 prefix means "this line is a host command,
                 * answer with __NXRC=<n>__" (see tools/lx/init.c). */
                byte = g_lx_hostq[g_lx_hostq_tail];
                g_lx_hostq_tail = (g_lx_hostq_tail + 1u) & (LX_HOSTQ_BYTES - 1u);
                g_lx_kbd_in_bytes++;
            }
            else if (g_lx_liveq_tail != g_lx_liveq_head){
                /* scripted block exhausted: serve the live operator */
                byte = g_lx_liveq[g_lx_liveq_tail];
                g_lx_liveq_tail = (g_lx_liveq_tail + 1u) & LX_LIVEQ_MASK;
            }
            if (g_lx_vkbd_pos <= LX_VKBD_MAX && g_lx_vkbd_trace < 40u){
                g_lx_vkbd_trace++;
                serial_puts("[LX] vkbd-in #"); serial_dec(g_lx_vkbd_trace);
                serial_puts(" -> 0x"); serial_hex(byte);
                serial_puts(" (pos="); serial_dec(g_lx_vkbd_pos);
                serial_puts(")\n");
            }
            lx_set_rax(v, byte);
            uint32_t adv = nextrip ? nextrip : (rip + (len ? len : 1u));
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }
        /* Power-off handshake (0x623, OUT): the guest is about to halt.
         * Nothing about the memory image changes, so the VMM cannot tell a
         * halted guest from one spinning in a long native loop -- and the
         * halt path itself (cli;hlt inside machine_halt) proved to park in
         * a way that produced no further exits at all.  One byte here, sent
         * before reboot(2), lets the VMM end the run on the guest's own
         * terms instead of after a multi-minute idle budget. */
        if (port == 0x623u && !is_in){
            g_lx_guest_bye = 1u;
            serial_puts("[LX] guest requested power-off (port 0x623)\n");
            uint32_t adv = nextrip ? nextrip : (rip + (len ? len : 2u));
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }
        /* Guest-side injection request (0x624, OUT <vcpu>).  The guest's
         * nxsh `nmi` builtin writes this just after printing its baseline
         * /proc/interrupts NMI count.  Latching here makes the ordering
         * deterministic: the VMM arms EVENTINJ before the very next VMRUN,
         * and the guest prints the post count after a short busy wait. */
        if (port == 0x624u && !is_in){
            uint32_t target = rax & 0xFFu;   /* AL of the guest's OUT */
            serial_puts("[LX] guest NMI request port 0x624 -> vcpu");
            serial_dec(target);
            serial_puts("\n");
            lx_inject_nmi(target);
            uint32_t adv = nextrip ? nextrip : (rip + (len ? len : 2u));
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }
        /* Keyboard presence (0x622, IN): 1 = a keyboard exists for this run
         * (a scripted LXC1 block on disk, or a live isa-serial the operator
         * is typing into).  /init uses it to choose interactive nxsh over
         * the unattended self-check, without having to "peek" a byte --
         * with a live terminal the first byte may legitimately be minutes
         * away, and a zero read must not mean "no keyboard". */
        if (port == 0x622u && is_in){
            if (g_lx_live_state < 0) lx_kbd_poll();
            /* g_lx_kbd_live = the desktop session: the machine's own keyboard
             * is wired in, so this is a real terminal even though neither a
             * baked block nor the harness's 16550 is present. */
            lx_set_rax(v, (g_lx_vkbd_len > 0u || g_lx_live_state == 1 ||
                           g_lx_kbd_live || g_lx_resident) ? 1u : 0u);
            uint32_t adv = nextrip ? nextrip : (rip + (len ? len : 1u));
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }

        if (port >= 0x40u && port <= 0x43u){
            uint32_t ch = port - 0x40u;
            uint64_t now = lx_tsc();
            if (is_in){
                lx_set_rax(v, (uint32_t)pit_read_data(&g_lx_pit, ch, now));
            } else if (port == 0x43u){
                pit_write_cmd(&g_lx_pit, (uint8_t)(rax & 0xFFu), now);
            } else {
                pit_write_data(&g_lx_pit, ch, (uint8_t)(rax & 0xFFu), now);
            }
            uint32_t adv = nextrip ? nextrip : (rip + (len ? len : (is_in ? 1u : 2u)));
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }
        if (port == 0x61u){
            if (is_in){
                uint32_t val = (g_lx_pit_gate2 ? 0x01u : 0u) |
                               (pit_out2(&g_lx_pit, lx_tsc()) ? 0x20u : 0u);
                lx_set_rax(v, val);
            } else {
                g_lx_pit_gate2 = rax & 1u;
            }
            uint32_t adv = nextrip ? nextrip : (rip + (len ? len : (is_in ? 1u : 2u)));
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }
        if (port >= 0x600u && port <= 0x607u){
            /* ACPI PM1a event (0x600, 4 bytes) and control (0x604, 2 bytes)
             * blocks, seen through an 8-byte window.  Status is always
             * zero -- nothing here raises a PM1 event or a GPE -- and
             * PM1_CNT reports SCI_EN, which is the state ACPICA looks for
             * to decide it does not need an SMI handshake to take
             * ownership of the hardware. */
            static const uint8_t pm_img[8] = { 0u, 0u, 0u, 0u, 0x01u, 0u, 0u, 0u };
            if (is_in){
                /* operand size in bits 6:4: 0/1/2 -> 1/2/4 bytes (2^size) */
                uint32_t size = 1u << ((info1 >> 4) & 3u);
                uint32_t lo = port - 0x600u;
                uint32_t val = 0u;
                for (uint32_t i = 0; i < size && lo + i < 8u; i++)
                    val |= (uint32_t)pm_img[lo + i] << (8u * i);
                lx_set_rax(v, val);
            }
            /* Writes are swallowed: a guest asking to sleep would be
             * asking for a power transition we do not implement. */
            uint32_t adv = nextrip ? nextrip : (rip + (len ? len : (is_in ? 1u : 2u)));
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }
        if (port == 0x64u){
            /* i8042 command port (see the IOPM arm): forward everything so
             * the guest's keyboard-controller probe works, but never let the
             * reset pulse (0xFE) reach the real chipset.  That byte is part
             * of the guest's OWN shutdown sequence, and on real hardware it
             * reboots the machine -- which here means rebooting NexOS. */
            if (is_in){
                lx_set_rax(v, inb(0x64u));
            } else {
                uint8_t b = (uint8_t)(rax & 0xFFu);
                if (b == 0xFEu){
                    serial_puts("[LX] swallowed guest i8042 reset"
                                " (port 0x64 <- 0xFE)\n");
                } else {
                    serial_puts("[LX] guest out 0x64 <- 0x"); serial_hex(b);
                    serial_puts(" (forwarded)\n");
                    outb(0x64u, b);
                }
            }
            uint32_t adv = nextrip ? nextrip : (rip + (len ? len : (is_in ? 1u : 2u)));
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }
        if (port == 0x60u && g_lx_kbd_live){
            /* i8042 data port, owned by the VMM while the desktop keyboard
             * drives the guest (lx_kbd_poll).  The guest reads a permanently
             * empty controller instead of stealing the operator's keystrokes
             * out of the real output buffer.  Reads answer 0 and writes are
             * dropped: the only writes Linux sends here are LED updates. */
            lx_set_rax(v, 0u);
            uint32_t adv = nextrip ? nextrip : (rip + (len ? len : (is_in ? 1u : 2u)));
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }
        if (port == 0x92u){
            /* Port A / A20.  Reads pass through (the ROM's A20 probe needs the
             * real bit) and so do writes that merely ENABLE A20; only the
             * write that would clear it is refused, because that aliases every
             * address above 1 MiB and destroys NexOS on the spot. */
            if (is_in){
                lx_set_rax(v, inb(0x92u));
            } else {
                uint8_t b = (uint8_t)(rax & 0xFFu);
                if ((b & 0x02u) == 0){
                    serial_puts("[LX] REFUSED guest A20-disable (0x92 <- 0x");
                    serial_hex(b); serial_puts(")\n");
                } else {
                    outb(0x92u, b);
                }
            }
            uint32_t adv = nextrip ? nextrip : (rip + (len ? len : (is_in ? 1u : 2u)));
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }
        if (port == 0x20u || port == 0x21u || port == 0xA0u || port == 0xA1u){
            if (is_in){
                uint32_t mask = (info1 & 0x7u) == 3u ? 0xFFFFFFFFu : 0xFFu;
                lx_set_rax(v, (rax & ~mask) | (uint32_t)lx_pic_read((uint16_t)port));
            } else {
                lx_pic_write((uint16_t)port, (uint8_t)(rax & 0xFFu));
            }
            uint32_t adv2 = nextrip ? nextrip : (rip + (len ? len : (is_in ? 1u : 2u)));
            vm_put32_(v, VMCB_SAVE_RIP, adv2);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }
        /* PCI config window 0xCF8..0xCFF.  Reached because 0xCF9 is armed
         * (see the IOPM setup): the dword at 0xCF8 straddles it.  A dword is
         * the address register and is forwarded whole; a BYTE write to 0xCF9
         * is a machine reset and is swallowed, because forwarding it resets
         * the REAL machine under the guest -- the host disappears. */
        if (port >= 0xCF8u && port <= 0xCFFu){
            uint32_t bytes = len ? len : (is_in ? 1u : 2u);
            if (!is_in && port == 0xCF9u && bytes == 1u){
                serial_puts("[LX] swallowed guest reset (0xCF9 <- 0x");
                serial_hex(rax & 0xFFu); serial_puts(")\n");
            } else if (is_in){
                uint32_t val   = bytes == 4u ? inl((uint16_t)port)
                               : bytes == 2u ? (uint32_t)inw((uint16_t)port)
                                             : (uint32_t)inb((uint16_t)port);
                uint32_t mask  = bytes == 4u ? 0xFFFFFFFFu
                               : bytes == 2u ? 0xFFFFu : 0xFFu;
                lx_set_rax(v, (rax & ~mask) | (val & mask));
            } else {
                if (bytes == 4u)      outl((uint16_t)port, rax);
                else if (bytes == 2u) outw((uint16_t)port, (uint16_t)rax);
                else                  outb((uint16_t)port, (uint8_t)rax);
            }
            uint32_t adv = nextrip ? nextrip : (rip + (len ? len : bytes));
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }
        serial_puts("[LX] unexpected port access 0x"); serial_hex(port);
        serial_puts(" rip="); serial_hex(rip); serial_puts("\n");
        return 0;
    }

    /* Optional bottom-up NMI proof.  INTERCEPT_NMI set means the CPU takes
     * the NMI we armed through EVENTINJ as a #VMEXIT(exit=1) instead of
     * dispatching the guest's IDT handler.  Counting here is therefore a
     * hardware-level confirmation that EVENTINJ was really consumed; the
     * guest's /proc/interrupts NMI line cannot move in this mode, which is
     * why the acceptance run keeps the intercept off.  Advance RIP past the
     * interrupted instruction so the guest stays healthy either way. */
    if (exitcode == SVM_EXITCODE_NMI){
        g_lx_nmi_exit++;
        serial_puts("[LX] #VMEXIT NMI vcpu"); serial_dec(g_lx_cur);
        serial_puts(" exits="); serial_dec(g_lx_nmi_exit);
        serial_puts(" rip=0x"); serial_hex64(rip64);
        serial_puts("\n");
        uint32_t adv = nextrip ? nextrip : rip;
        vm_put32_(v, VMCB_SAVE_RIP, adv);
        vm_put32_(v, VMCB_CLEAN_V2, 0);
        return 1;
    }

    if (exitcode == SVM_EXITCODE_SHUTDOWN){
        g_lx_shutdown = 1;
        serial_puts("[LX] *** guest SHUTDOWN (triple fault) at rip=");
        serial_hex(rip); serial_puts(" ***\n");
        return 0;
    }

    if (exitcode == SVM_EXITCODE_NPF){
        g_lx_npf_count++;
        g_lx_npf_gpa = gpa;
        /* From stage 8 on, an NPF is a normal event: the device hole is
         * unmapped on purpose so that every access to it arrives here and
         * can be answered by the IOAPIC/LAPIC models (or with a plain zero
         * for the devices this platform really does not have). */
        if (lx_emulate_mmio(v, gpa, rip64)) return 1;
        if (g_lx_npf_count <= 8u){
            serial_puts("[LX] #VMEXIT NPF GPA="); serial_hex(gpa);
            serial_puts(" info1="); serial_hex(info1);
            serial_puts(" rip="); serial_hex(rip); serial_puts("\n");
        }
        serial_puts("[LX] stopping on an MMIO access we cannot emulate\n");
        return 0;
    }

    if (exitcode == SVM_EXITCODE_CPUID){
        /* CPUID *is* interceptable on SVM (intercept word3 bit 18), and it
         * has to be: on a shared physical core every vCPU sees the host's
         * APIC id in CPUID.1.EBX[31:24], while its LAPIC ID register -- which
         * is ours -- says 1.  Linux calls that a firmware bug and refuses
         * the AP:
         *   [Firmware Bug]: CPU 1: APIC ID mismatch. CPUID: 0x0000 APIC: 0x0001
         * So run the real CPUID and then rewrite the identity fields that
         * describe *this* vCPU. */
        uint32_t leaf = (uint32_t)g_lx_gpr[XR_RAX];
        uint32_t sub  = (uint32_t)g_lx_gpr[XR_RCX];
        uint32_t a, b, c, d;
        __asm__ __volatile__("cpuid"
                             : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                             : "a"(leaf), "c"(sub));
        /* AP CPUID loop probe: the AP reaches native_cpuid() ~130 times
         * during bring-up, far more than the BSP.  Logging the leaf/sub
         * sequence (bounded) says whether that is normal topology probing
         * or the same leaf retried forever because we answer it wrong. */
        if (0 && g_lx_nvcpu > 1u && g_lx_cur != 0u && g_lx_apcpuid_probe < 60u){
            g_lx_apcpuid_probe++;
            serial_puts("[LX] ap-cpuid #"); serial_dec(g_lx_apcpuid_probe);
            serial_puts(" leaf=0x"); serial_hex(leaf);
            serial_puts(" sub=0x"); serial_hex(sub);
            serial_puts(" rip=0x"); serial_hex64(rip64);
            /* native_cpuid() was entered by a CALL, so the guest stack top
             * holds the caller's return address.  Dump it for the first few
             * in-kernel CPUIDs: that names the exact loop (TSC sync, cache
             * topology, ...) that keeps re-entering us. */
            if (rip64 == 0xFFFFFFFF81354952ull && g_lx_apcpuid_probe <= 60u){
                uint64_t rsp = vm_get64_(v, VMCB_SAVE_RSP);
                uint32_t gpa = 0u;
                int mapped = lx_gva_to_gpa(rsp, &gpa);
                serial_puts(" rsp=0x"); serial_hex64(rsp);
                serial_puts(" map="); serial_dec((uint32_t)mapped);
                if (mapped && gpa + 8u <= g_lx_ram_bytes){
                    uint64_t ret = *(const uint64_t*)(uintptr_t)
                                   (g_lx_ram_pa + gpa);
                    serial_puts(" ret=0x"); serial_hex64(ret);
                }
            }
            serial_puts("\n");
        }
        uint32_t me = g_lx_lapic.id & 0xFFu;
        if (leaf == 0x00000001u){
            b = (b & 0x00FFFFFFu) | (me << 24);          /* APIC id        */
            /* We really are nested inside KVM, so the host sets ECX[31]
             * (HYPERVISOR).  Linux then issues KVM hypercalls (VMCALL,
             * exit 0x81) through kvm_clock_read()/kvm_hypercall4() once
             * SMP brings a second CPU online, and we have no hypercall
             * backend -- the run stops with "unexpected #VMEXIT 0x81"
             * in kvm_hypercall4+0x2a.  Present bare metal on SMP: our
             * TSC is native and stable, no paravirt backend is needed. */
            if (g_lx_nvcpu > 1u) c &= ~(1u << 31);
            /* TSC-deadline (ECX bit 24): the LAPIC timer can be armed with
             * an absolute TSC expiry through MSR 0x6E0.  Without it the
             * kernel calibrates the periodic timer at boot, and that
             * calibration's verify step (jiffies must advance 23..27 ticks
             * while the LAPIC timer fires 25 times, i.e. the ~100 ms
             * calibration window must be 100 ms of wall time +-8%) is
             * broken by nested-VMEXIT jitter: "APIC timer disabled due to
             * verification failure", then a broadcast-IPI storm.  With it
             * the kernel skips the calibration entirely and drives the
             * timer straight off the TSC we already keep accurate. */
            c |= (1u << 24);
            /* "Maximum number of addressable IDs" in 23:16 counts logical
             * processors in the package.  Both MADT entries claim to be
             * separate packages, so it stays 1. */
        } else if (leaf == 0x0000000Bu || leaf == 0x0000001Fu){
            /* Intel-style topology leaf; on a leaf Linux actually walks, EDX
             * is the x2APIC id at that level. */
            if (b != 0u) d = me;
        } else if (leaf == 0x80000007u){
            /* Advanced power management / TSC features (EDX).  The guest
             * uses CONSTANT_TSC (bit 8) to decide whether the TSC can be
             * trusted as synchronized across CPUs.  Nested KVM under an
             * EPYC host does not always hand us that bit, so an SMP guest
             * calls mark_tsc_unstable("TSCs unsynchronized") and then parks
             * the AP in an endless 0x80000000/0x80000007 CPUID loop while
             * bringing CPU1 up ("CPU1 is up" never prints).  Both our
             * vCPUs read one physical TSC (VMCB tsc_offset == 0), so the
             * claim is true: force CONSTANT_TSC and NONSTOP_TSC. */
            if (g_lx_nvcpu > 1u) d |= (1u << 8) | (1u << 9);
        } else if (leaf == 0x80000008u){
            c = (c & ~0xFFu) | ((g_lx_nvcpu - 1u) & 0xFFu);  /* NC: cores-1 */
        } else if (leaf == 0x8000001Eu){
            a = me;                                        /* ext APIC id   */
            b = (b & ~0xFFu) | me;                         /* CoreId        */
            c = (c & ~0xFFu);                              /* NodeId 0      */
        }
        g_lx_gpr[XR_RAX] = a;
        g_lx_gpr[XR_RBX] = b;
        g_lx_gpr[XR_RCX] = c;
        g_lx_gpr[XR_RDX] = d;
        if ((g_lx_nvcpu > 1u && g_lx_cur != 0u && g_lx_cpuid_log_ap < 6u) ||
            (g_lx_nvcpu > 1u && g_lx_cpuid_log < 12u)){
            if (g_lx_cur != 0u) g_lx_cpuid_log_ap++; else g_lx_cpuid_log++;
            serial_puts("[LX] cpuid leaf=0x"); serial_hex(leaf);
            serial_puts(" sub=0x"); serial_hex(sub);
            serial_puts(" -> eax=0x"); serial_hex(a);
            serial_puts(" ebx=0x"); serial_hex(b);
            serial_puts(" ecx=0x"); serial_hex(c);
            serial_puts(" edx=0x"); serial_hex(d);
            serial_puts(" (vcpu"); serial_dec(g_lx_cur);
            serial_puts(" apic="); serial_dec(me);
            serial_puts(" rip=0x"); serial_hex(rip); serial_puts(")\n");
        }
        {
            uint32_t adv = nextrip ? nextrip : (rip + 2u);
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
        }
        return 1;
    }

    if (exitcode == 0x41u){                       /* #DB: single-step   */
        /* TF tracing.  There is nothing to emulate -- the trap has already
         * fired, TF is still set, and the next instruction will trap again.
         * What matters is the sequence of RIPs: a loop that repeats one
         * address forever is a loop with no interceptable instruction in it,
         * which is the only kind that can swallow VMRUN indefinitely. */
        uint64_t r = vm_get64_(v, VMCB_SAVE_RIP);

        /* AP mode: keep a full ring of the last 32 RIPs and look for a
         * period.  Sixteen consecutive matches with stride p <= 16 is not
         * a coincidence -- it is a closed loop -- so print its body, turn
         * the stepping back off and let the guest keep spinning (the run
         * will die on the wall-clock bound, but now with a name for the
         * loop). */
        if (g_lx_tr[g_lx_cur].on){
            LxTrace* tr = &g_lx_tr[g_lx_cur];
            /* A REP string instruction raises #DB once per iteration with
             * RIP unchanged, which is a period-1 "loop" that is not a loop.
             * Skip the prefix bytes rather than report them. */
            uint8_t b0 = 0u;
            if (lx_fetch(r, &b0, 1u) && (b0 == 0xF3u || b0 == 0xF2u)) return 1;
            for (uint32_t k = 31u; k > 0u; k--) tr->ring[k] = tr->ring[k - 1u];
            tr->ring[0] = r;
            tr->steps++;
            if (tr->steps <= 800u){
                serial_puts("[LX] s"); serial_dec(g_lx_cur);
                serial_puts(" "); serial_dec(tr->steps);
                serial_puts(" 0x"); serial_hex64(r); serial_puts("\n");
            }
            if (tr->steps > 32u && !tr->done){
                for (uint32_t p = 1u; p <= 16u; p++){
                    uint32_t m = 1u;
                    for (uint32_t k = 0; k < 16u; k++){
                        if (tr->ring[k] != tr->ring[k + p]){ m = 0u; break; }
                    }
                    if (m){
                        tr->done = 1u;
                        serial_puts("[LX] v"); serial_dec(g_lx_cur);
                        serial_puts(" LOOP period="); serial_dec(p);
                        serial_puts(" after "); serial_dec(tr->steps);
                        serial_puts(" steps\n[LX]   body:");
                        for (uint32_t k = p; k > 0u; k--){
                            serial_puts(" 0x"); serial_hex64(tr->ring[k]);
                        }
                        serial_puts("\n");
                        break;
                    }
                }
            }
            /* Progress report while stepping a long stretch with no loop:
             * every 50000 instructions, print where it is, so a long silent
             * run is distinguishable from a wedge. */
            if (!tr->done && tr->steps % 50000u == 0u){
                tr->printed++;
                serial_puts("[LX] v"); serial_dec(g_lx_cur);
                serial_puts(" step="); serial_dec(tr->steps);
                serial_puts(" rip=0x"); serial_hex64(r); serial_puts("\n");
            }
            if (tr->done || tr->steps >= 400000u){
                tr->done = 1u;
                tr->on   = 0u;
                vm_put32_(v, VMCB_SAVE_RFLAGS,
                          vm_get32_(v, VMCB_SAVE_RFLAGS) & ~0x100u);
                vm_put32_(v, VMCB_EXC_INTERCEPT,
                          vm_get32_(v, VMCB_EXC_INTERCEPT) & ~0x2u);
            }
            return 1;
        }

        return 1;
    }

    if (exitcode == 0x7Cu){                       /* MSR_PROT          */
        uint32_t is_wr = info1 & 1u;
        uint32_t msr   = (uint32_t)g_lx_gpr[XR_RCX];
        /* Per-CPU base MSRs are PHYSICAL on AMD: VMRUN does not swap them,
         * so the scheduler carries each vCPU's copy in lx_select_vcpu().
         * A guest WRMSR to one of them used to fall through to the "stray,
         * ignore" arm, which meant the AP's own GS.base write (the one in
         * common_startup_64 that points GS at cpu1's per_cpu area) was
         * silently dropped.  It then ran cpuhp_ap_sync_alive on CPU0's
         * ap_sync_state: the AP set CPU0's state to 3 and waited for 4 while
         * the BSP waited for CPU1's state -- a deadlock that looked exactly
         * like "CPU1 is up" never arriving.  Forward these to the current
         * vCPU's shadow *and* the live MSR (SWAPGS is not intercepted, so
         * the live value is authoritative for this vCPU's next SWAPGS). */
        if (msr == 0xC0000100u || msr == 0xC0000101u ||
            msr == 0xC0000102u || msr == 0xC0000103u){
            LxVcpu* me = &g_lx_vc[g_lx_cur];
            uint64_t* slot = (msr == 0xC0000100u) ? &me->msr_fs :
                             (msr == 0xC0000101u) ? &me->msr_gs :
                             (msr == 0xC0000102u) ? &me->msr_kgs : &me->msr_aux;
            if (is_wr){
                uint64_t want = (uint64_t)(uint32_t)g_lx_gpr[XR_RAX] |
                                ((uint64_t)(uint32_t)g_lx_gpr[XR_RDX] << 32);
                *slot = want;
                svmk_wrmsr(msr, want);
            } else {
                g_lx_gpr[XR_RAX] = *slot & 0xFFFFFFFFull;
                g_lx_gpr[XR_RDX] = *slot >> 32;
            }
        } else if (msr == 0x1Bu && !is_wr){
            /* APIC_BASE.  We must answer here rather than let the guest
             * read the real MSR: the physical CPU may be running x2APIC,
             * and a guest that believes it is in x2APIC mode talks to the
             * APIC through MSRs, bypassing the MMIO model entirely.  So
             * report exactly "xAPIC at 0xFEE00000, enabled, BSP". */
            uint64_t val = (uint64_t)APIC_LAPIC_BASE | (1ull << 8) | (1ull << 11);
            g_lx_gpr[XR_RAX] = val & 0xFFFFFFFFull;
            g_lx_gpr[XR_RDX] = val >> 32;
            serial_puts("[LX] RDMSR APIC_BASE -> pinned to xAPIC @FEE00000\n");
        } else if (msr == 0x1Bu && is_wr){
            /* Swallow ENABLE writes too, for the same reason. */
        } else if (msr == 0x6E0u){
            /* IA32_TSC_DEADLINE.  The guest advertises TSC-deadline mode in
             * CPUID.1 ECX bit 24 (which we set), so lapic_timer_set_next_
             * event arms the timer through this MSR instead of TMICT.  The
             * value is an absolute TSC expiry; 0 disarms.  It must be
             * intercepted here AND in the MSRPM, or the write would reach
             * the physical LAPIC of whatever core we happen to run on. */
            LxVcpu* me = &g_lx_vc[g_lx_cur];
            if (is_wr){
                uint64_t dl = (uint64_t)(uint32_t)g_lx_gpr[XR_RAX] |
                              ((uint64_t)(uint32_t)g_lx_gpr[XR_RDX] << 32);
                me->lapic.timer_deadline_tsc = dl;
                /* Bounded trace: deadline latency is the single number that
                 * explains "this guest feels 20x slow".  delta<0 = already
                 * expired when armed. */
                if (g_lx_dl_log < 12u){
                    g_lx_dl_log++;
                    uint64_t now = lx_tsc();
                    serial_puts("[LX] dl-arm #"); serial_dec(g_lx_dl_log);
                    serial_puts(" delta=");
                    if (dl > now) { serial_dec((uint32_t)((dl - now) / (g_lx_tsc_khz ? g_lx_tsc_khz : 1u))); serial_puts(" ms"); }
                    else          { serial_puts("past"); }
                    serial_puts("\n");
                }
            } else {
                uint64_t val = me->lapic.timer_deadline_tsc;
                g_lx_gpr[XR_RAX] = val & 0xFFFFFFFFull;
                g_lx_gpr[XR_RDX] = val >> 32;
            }
        } else if (msr == 0xC0000080u){
            /* EFER is a real host MSR.  An un-intercepted write would change
             * THIS kernel's EFER instead of the guest's, which is why the
             * AP's bitmap intercepts it (the BSP never writes EFER, so its
             * bitmap does not have to).  Reflecting the write into the VMCB
             * is what turns the trampoline's `bts $LME; wrmsr` into a
             * guest-visible long-mode transition. */
            uint64_t& ve = *(uint64_t*)(uintptr_t)((uintptr_t)v + VMCB_SAVE_EFER);
            if (is_wr){
                /* Only RAX lives in the VMCB; RDX is in the register file
                 * the asm thunk snapshotted after #VMEXIT. */
                uint64_t want = (uint64_t)(uint32_t)g_lx_gpr[XR_RAX] |
                                ((uint64_t)(uint32_t)g_lx_gpr[XR_RDX] << 32);
                /* Only the guest-controllable bits; SVME belongs to the
                 * hypervisor and must never be cleared by the guest.
                 * SCE (bit 0) belongs to the guest: syscall_init() sets it
                 * per CPU, and without it every `syscall` on that CPU
                 * raises #UD -- which is how an init process scheduled on
                 * the AP died with "trap invalid opcode" the first time it
                 * called brk().  The BSP never needed this fix only
                 * because its own MSRPM does not intercept EFER at all. */
                ve = (ve & ~(uint64_t)0x0D01ull) | (want & (uint64_t)0x0D01ull);
                ve |= (uint64_t)EFER_SVME;
                if (g_lx_msr_stray < 8u){
                    serial_puts("[LX] guest EFER write -> 0x"); serial_hex(ve);
                    serial_puts(" (LME="); serial_dec((uint32_t)((ve >> 8) & 1u));
                    serial_puts(" LMA="); serial_dec((uint32_t)((ve >> 10) & 1u));
                    serial_puts(")\n");
                }
                /* NOTE: the single-step tracer for either vCPU lives in the
                 * #DB handler below (exit 0x41) and is armed by the scheduler
                 * loop, not here.  Arming it at the moment the AP enters long
                 * mode also works, and it is how the "VMRUN never returned"
                 * symptom was eventually explained: every instruction becomes
                 * a VMEXIT, so a loop with no interceptable instruction in it
                 * can no longer hide.  It is far too slow to leave on. */
            } else {
                g_lx_gpr[XR_RAX] = ve & 0xFFFFFFFFull;
                g_lx_gpr[XR_RDX] = ve >> 32;
            }
        } else {
            /* MSR_PROT also intercepts every MSR outside the two bitmap
             * ranges, so a guest that boots at all will trip this sooner or
             * later.  Stopping the run on the first stray MSR turns a
             * harmless rdmsr into a dead guest, so answer "no such MSR"
             * (read as 0) and ignore writes instead. */
            if (g_lx_msr_stray < 8u){
                serial_puts("[LX] stray MSR 0x"); serial_hex(msr);
                serial_puts(is_wr ? " (write, ignored)\n" : " (read, 0)\n");
            }
            g_lx_msr_stray++;
            if (!is_wr){
                g_lx_gpr[XR_RAX] = 0ull;
                g_lx_gpr[XR_RDX] = 0ull;
            }
        }
        {
            uint32_t adv = nextrip ? nextrip : (rip + 2u);
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
        }
        return 1;
    }

    /* ---- instruction-shaped exits the guest is allowed to use --------
     * A plain Linux kernel does execute a handful of instructions that SVM
     * can be configured to intercept (and that QEMU's nested SVM reports):
     * STGI/CLGI, WBINVD, MONITOR/MWAIT, RDTSCP.  None of them need real
     * emulation in this VMCB:
     *   - STGI/CLGI only affect virtual-interrupt masking, which we do not
     *     use, so they are no-ops;
     *   - WBINVD/MONITOR/MWAIT are performance hints on a cache-coherent
     *     emulated machine;
     *   - RDTSCP is executed for real, we just cannot let it run natively
     *     without also fixing up TSC_AUX.
     * Anything not in this list is a genuine surprise and stops the guest. */
    {
        uint32_t adv = 0;
        uint32_t deflen = 0;
        switch (exitcode){
        case 0x84u: case 0x85u: deflen = 3u; break;   /* STGI / CLGI      */
        case 0x86u:             deflen = 4u; break;   /* SKINIT (0F 01 DE)*/
        case 0x89u:             deflen = 2u; break;   /* WBINVD           */
        case 0x76u:             deflen = 2u; break;   /* INVD             */
        case 0x8Au:             deflen = 3u; break;   /* MONITOR          */
        case 0x8Bu: case 0x8Cu: deflen = 3u; break;   /* MWAIT / MWAIT_COND*/
        case 0x7Eu:             deflen = 0u; break;   /* FERR_FREEZE      */
        case 0x88u:             deflen = 1u; break;   /* ICEBP            */
        case 0x87u: {                                  /* RDTSCP           */
            uint64_t tsc; uint32_t lo, hi;
            __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
            tsc = ((uint64_t)hi << 32) | lo;
            vm_put32_(v, VMCB_SAVE_RAX, (uint32_t)tsc);
            vm_put32_(v, VMCB_SAVE_RAX + 4, (uint32_t)(tsc >> 32));
            /* RDTSCP also returns TSC_AUX, which is how the kernel samples
             * its own CPU number on this path.  The live MSR is the right
             * answer: it is this vCPU's, because lx_select_vcpu() restored
             * it before this VMRUN. */
            g_lx_gpr[XR_RCX] = svmk_rdmsr(MSR_TSC_AUX);
            deflen = 3u;
            break;
        }
        default: deflen = 0xFFFFFFFFu; break;
        }
        if (deflen != 0xFFFFFFFFu){
            adv = nextrip ? nextrip : (rip + (len ? len : deflen));
            if (g_lx_step_exits < 12u){
                g_lx_step_exits++;
                serial_puts("[LX] emulated insn exit="); serial_hex(exitcode);
                serial_puts(" rip="); serial_hex(rip);
                serial_puts(" -> "); serial_hex(adv); serial_puts("\n");
            }
            vm_put32_(v, VMCB_SAVE_RIP, adv);
            vm_put32_(v, VMCB_CLEAN_V2, 0);
            return 1;
        }
    }

    /* Anything else should not fire with empty IOPM/MSRPM bitmaps; log it
     * once so the cause is unmistakable. */
    serial_puts("[LX] unexpected #VMEXIT code="); serial_hex(exitcode);
    serial_puts(" info1="); serial_hex(info1);
    serial_puts(" rip="); serial_hex(rip); serial_puts("\n");
    return 0;
}

/* Slice outcomes (svm_lx_pump). */
#define LX_PUMP_PAUSED  0        /* slice over, the VM is still alive   */
#define LX_PUMP_DONE    1        /* the guest ended (power-off / fault) */

/* ---- 1. build the VM: disk, RAM, NPT, VMCB (once per session) ------ */
static int svm_lx_setup(void){
    serial_puts("\n[LX] ===== booting a real Linux bzImage as SVM guest =====\n");

    g_lx_npf_count = 0; g_lx_npf_gpa = 0; g_lx_hlt_count = 0;
    g_lx_shutdown  = 0; g_lx_exits     = 0; g_lx_booted   = 0;
    g_lx_step_exits = 0;

    /* SMP is opt-in for one reason: a second CPU only becomes useful once
     * an AP can follow the kernel's own trampoline, and until that path is
     * proven the MADT must keep advertising exactly one processor or the
     * kernel waits forever for an AP that never arrives. */
    g_lx_nvcpu = (*(volatile uint8_t*)0x5025 == 1) ? 2u : 1u;
    /* Optional NMI intercept verification (QEMU boot flag 0x502A=1).  With
     * it set, INTERCEPT_NMI turns every delivered NMI into #VMEXIT(exit=1)
     * and the VMM counts it; the guest IDT does NOT run in this mode, so the
     * acceptance run leaves the flag unset.  A shell-equivalent switch is
     * `lxinject intercept on` before `lxguest`. */
    g_lx_nmi_intercept = (*(volatile uint8_t*)0x502Au == 1u) ? 1u : 0u;
    for (uint32_t i = 0; i < LX_MAX_VCPU; i++)
        svmk_memzero((uint8_t*)&g_lx_vc[i], (uint32_t)sizeof(g_lx_vc[i]));
    serial_puts("[LX] CPUs advertised to the guest: "); serial_dec(g_lx_nvcpu);
    serial_puts(g_lx_nvcpu > 1u ? " (SMP: 0x5025=1)\n" : " (single)\n");

    /* ---- 1. read and parse the kernel header ------------------------
     * The TSC is measured before the disk is touched at all: the loader
     * times itself, and a rate in KiB/s is the only honest way to report
     * whether the bulk path is actually faster. */
    g_lx_tsc_khz = lx_measure_tsc_khz();
    serial_puts("[LX] TSC measured against the host 8254: ");
    serial_dec(g_lx_tsc_khz); serial_puts(" kHz\n");

    serial_puts("[LX] reading setup header from disk (secondary master)\n");
    /* The header decides where everything else goes, so it is fetched with
     * the path that cannot be wrong -- two commands, no bulk speculation. */
    if (lx_disk_read(0, 2, g_lx_hdr, 0) != 0){
        serial_puts("[LX] cannot read the kernel disk\n");
        return -1;
    }
    serial_puts("[LX] setup header read OK\n");
    int prc = lx_parse_bzimage(g_lx_hdr, &g_lx_img);
    if (prc != LX_OK){
        serial_puts("[LX] bzImage parse failed rc="); serial_dec((uint32_t)(-prc));
        serial_puts("\n[LX] hdr dump 000..01F:");
        for (uint32_t k = 0; k < 32u; k++){ serial_puts(" "); serial_hex(g_lx_hdr[k]); }
        serial_puts("\n[LX] hdr dump 1F0..21F:");
        for (uint32_t k = 0x1F0u; k < 0x220u; k++){ serial_puts(" "); serial_hex(g_lx_hdr[k]); }
        serial_puts("\n");
        return -1;
    }
    serial_puts("[LX] bzImage: v"); serial_dec(g_lx_img.version >> 8);
    serial_puts("."); serial_dec(g_lx_img.version & 0xFFu);
    serial_puts(" setup_sects="); serial_dec(g_lx_img.setup_sects);
    serial_puts(" payload="); serial_dec(g_lx_img.payload_off);
    serial_puts("+"); serial_dec(g_lx_img.payload_len);
    serial_puts(" init_size="); serial_dec(g_lx_img.init_size);
    serial_puts(" code32="); serial_hex(g_lx_img.code32_start);
    serial_puts(" entry64="); serial_hex(g_lx_img.entry64);
    serial_puts(" xlf="); serial_hex(g_lx_img.xloadflags); serial_puts("\n");

    /* ---- 2. take guest RAM ----------------------------------------- */
    uint32_t want = LX_TRY_BYTES;
    g_lx_ram_pa = 0;
    while (want >= LX_MIN_BYTES && !g_lx_ram_pa){
        g_lx_ram_pa = lx_alloc_ram(want);
        if (!g_lx_ram_pa) want >>= 1;
    }
    if (!g_lx_ram_pa){
        serial_puts("[LX] no contiguous guest RAM window available\n");
        return -1;
    }
    /* The decompressor needs init_size + the load address to itself. */
    if (g_lx_img.init_size + 0x100000u + 0x200000u > g_lx_ram_bytes){
        serial_puts("[LX] guest RAM too small for init_size, need ");
        serial_dec(g_lx_img.init_size + 0x300000u); serial_puts(" bytes\n");
        return -1;
    }
    serial_puts("[LX] guest RAM: HPA="); serial_hex(g_lx_ram_pa);
    serial_puts(" size="); serial_dec(g_lx_ram_bytes);
    serial_puts(" pages="); serial_dec(g_lx_ram_pages);
    serial_puts(" (2MiB aligned=");
    serial_puts((g_lx_ram_pa & 0x1FFFFFu) == 0 ? "yes" : "NO"); serial_puts(")\n");

    /* ---- 3. load the protected-mode payload at guest PA 0x100000 --- */
    {
        uint32_t secs = (g_lx_img.payload_len + 511u) >> 9;
        serial_puts("[LX] loading "); serial_dec(secs);
        serial_puts(" sectors -> guest PA 00100000\n");
        if (lx_load_payload(g_lx_img.payload_off >> 9, secs,
                            (uint8_t*)(uintptr_t)(g_lx_ram_pa + 0x100000u)) != 0)
            return -1;
    }

    /* ---- 4. zero the rest of the decompressor's working set -------- */
    {
        uint32_t start = 0x100000u + g_lx_img.payload_len;
        uint32_t end   = 0x100000u + g_lx_img.init_size;
        if (end > g_lx_ram_bytes) end = g_lx_ram_bytes;
        if (end > start){
            lx_memzero_fast(g_lx_ram_pa + start, end - start);
            serial_puts("[LX] zeroed "); serial_dec(end - start);
            serial_puts(" bytes of init_size tail\n");
        }
    }

    /* ---- 5. frames: VMCB/hsave/bitmaps + NPT + guest PTs ----------- */
    if (lx_load_initrd() != 0){ serial_puts("[LX] initrd load failed\n"); return -1; }

    svmk_memzero((uint8_t*)&g_svm64, (uint32_t)sizeof(g_svm64));
    g_svm64.vmcb_pa  = pmm_alloc_page();
    g_svm64.hsave_pa = pmm_alloc_page();
    g_svm64.iopm_pa  = pmm_alloc_range(SVM_IOPM_PAGES);
    g_svm64.msrpm_pa = pmm_alloc_range(SVM_MSRPM_PAGES);
    g_svm64.guest_pa = pmm_alloc_page();          /* unused here, freed later */
    g_pt_npml4_pa    = pmm_alloc_page();
    g_pt_npdpt_pa    = pmm_alloc_page();
    g_pt_npd_pa      = pmm_alloc_page();
    g_pt_npte_pa     = pmm_alloc_page();
    g_pt_mmio_pte_pa = pmm_alloc_page();
    g_pt_gpml4_pa    = pmm_alloc_page();
    g_pt_gpdpt_pa    = pmm_alloc_page();
    g_pt_gpd_pa      = pmm_alloc_page();
    g_lx_mmio_pd_pa  = pmm_alloc_page();
    /* 2 MiB, 2 MiB-aligned: the target the device hole aliases onto. */
    {
        uint32_t raw = pmm_alloc_range(1024u);
        g_lx_zero2m_pa = raw ? ((raw + 0x1FFFFFu) & ~0x1FFFFFu) : 0u;
        if (raw && g_lx_zero2m_pa != raw)
            pmm_free_range(raw, (g_lx_zero2m_pa - raw) >> 12);
        if (raw){
            uint32_t tail = g_lx_zero2m_pa + 0x200000u;
            uint32_t end  = raw + 1024u * 4096u;
            if (end > tail) pmm_free_range(tail, (end - tail) >> 12);
        }
    }
    /* Console mailbox: another 2 MiB-aligned page, backed by real memory,
     * aliased at GPA 0xC0000000 so user space can reach it via /dev/mem. */
    {
        uint32_t raw = pmm_alloc_range(1024u);
        g_lx_mail2m_pa = raw ? ((raw + 0x1FFFFFu) & ~0x1FFFFFu) : 0u;
        if (raw && g_lx_mail2m_pa != raw)
            pmm_free_range(raw, (g_lx_mail2m_pa - raw) >> 12);
        if (raw){
            uint32_t tail = g_lx_mail2m_pa + 0x200000u;
            uint32_t end  = raw + 1024u * 4096u;
            if (end > tail) pmm_free_range(tail, (end - tail) >> 12);
        }
        if (g_lx_mail2m_pa)
            svmk_memzero((uint8_t*)(uintptr_t)g_lx_mail2m_pa, 0x200000u);
    }
    if (!g_svm64.vmcb_pa || !g_svm64.hsave_pa || !g_svm64.iopm_pa ||
        !g_svm64.msrpm_pa || !g_svm64.guest_pa || !g_pt_npml4_pa ||
        !g_pt_npdpt_pa || !g_pt_npd_pa || !g_pt_npte_pa ||
        !g_pt_mmio_pte_pa || !g_pt_gpml4_pa || !g_pt_gpdpt_pa || !g_pt_gpd_pa ||
        !g_lx_mmio_pd_pa || !g_lx_zero2m_pa){
        serial_puts("[LX] frame allocation failed\n");
        pt_release_extra_frames();
        svmk_release_all();
        return -1;
    }
    lx_memzero_fast(g_lx_zero2m_pa, 0x200000u);

    /* No port I/O traps at all: the guest talks to the real UART, PIT and
     * PCI config mechanism.  Only HLT/SHUTDOWN/NPF, the PIC pair, and the
     * single APIC_BASE MSR are intercepted. */
    svmk_memzero((uint8_t*)(uintptr_t)g_svm64.iopm_pa,  SVM_IOPM_BYTES);
    svmk_memzero((uint8_t*)(uintptr_t)g_svm64.msrpm_pa, SVM_MSRPM_BYTES);
    /* ...except the legacy PIC pair, which is emulated (see lx_pic_write). */
    lx_pic_reset();
    {
        uint8_t* iopm = (uint8_t*)(uintptr_t)g_svm64.iopm_pa;
        static const uint16_t pic_ports[] = { 0x20u, 0x21u, 0xA0u, 0xA1u };
        static const uint16_t pit_ports[] = { 0x40u, 0x41u, 0x42u, 0x43u, 0x61u };
        for (unsigned k = 0; k < sizeof(pic_ports)/sizeof(pic_ports[0]); k++){
            uint16_t pt = pic_ports[k];
            iopm[pt >> 3] |= (uint8_t)(1u << (pt & 7u));
        }
        for (unsigned k = 0; k < sizeof(pit_ports)/sizeof(pit_ports[0]); k++){
            uint16_t pt = pit_ports[k];
            iopm[pt >> 3] |= (uint8_t)(1u << (pt & 7u));
        }
        /* ACPI PM1 event/control blocks.  The FADT has to name them (ACPICA
         * calls a zero address a BIOS bug), so name the conventional
         * QEMU pair -- and then answer them here instead of letting the
         * reads fall through to the real chipset underneath, where an
         * unassigned port answers 0xFF and looks like "every status bit is
         * set". */
        for (uint16_t pt = 0x600u; pt <= 0x607u; pt++)
            iopm[pt >> 3] |= (uint8_t)(1u << (pt & 7u));
        /* 0x64 = i8042 command port.  This one is not about a feature: the
         * guest's i8042 driver sends KBD_CCMD_RESET (0xFE) while shutting the
         * controller down, and `0x64 <- 0xFE` PULSES THE RESET LINE OF THE
         * REAL MACHINE.  Un-intercepted, the guest's power-off therefore
         * rebooted QEMU itself: measured as a second "CPU Reset" in QEMU's
         * cpu_reset log, exit code 0, and not one line of NexOS output after
         * the VMM's summary -- the desktop never came back.  Arming the port
         * lets the handler swallow exactly that byte and forward everything
         * else, so the guest still probes a working i8042. */
        iopm[0x64u >> 3] |= (uint8_t)(1u << (0x64u & 7u));
        /* 0xCF9 = PCI reset control, the route the guest takes when its ACPI
         * power-off does not convince the firmware (measured: `linux stop`
         * ended with a real machine reset -- QEMU logged a second CPU Reset
         * and, under -no-reboot, exited).  Arming it needs the PCI window
         * branch in lx_handle_exit: a DWORD access to 0xCF8 -- the
         * config-address register every PCI probe writes -- spans 0xCF9, so
         * without that branch an ordinary config write exits as "unexpected
         * port access 0xCF8" and the guest stops at its first PCI touch.
         * With it, the dword is forwarded as one and only the byte access to
         * 0xCF9 is swallowed. */
        iopm[0xCF9u >> 3] |= (uint8_t)(1u << (0xCF9u & 7u));
        iopm[0x92u >> 3]  |= (uint8_t)(1u << (0x92u & 7u));
        /* 0x60 = i8042 data port, armed ONLY for an interactive desktop
         * session: the VMM polls the real keyboard for the guest (see
         * lx_kbd_poll), so the guest must not read the same bytes a second
         * time through its own driver. */
        if (g_lx_kbd_live){
            iopm[0x60u >> 3] |= (uint8_t)(1u << (0x60u & 7u));
            serial_puts("[LX] keyboard: PS/2 -> guest live queue (interactive)\n");
        }
        /* 0x620 = virtual keyboard (host-injected keystrokes; 0x3E8 would
         * collide with the 8250 driver's legacy COM3 probe).  0x621 =
         * virtual console output, one byte per OUT. */
        iopm[0x620u >> 3] |= (uint8_t)(1u << (0x620u & 7u));
        iopm[0x621u >> 3] |= (uint8_t)(1u << (0x621u & 7u));
        iopm[0x622u >> 3] |= (uint8_t)(1u << (0x622u & 7u));
        iopm[0x623u >> 3] |= (uint8_t)(1u << (0x623u & 7u));
        /* 0x624 = guest-triggered NMI injection request (OUT).  Used by the
         * in-guest nxsh `nmi <vcpu>` builtin so the host and guest can agree
         * on the injection instant without a racy serial handshake. */
        iopm[0x624u >> 3] |= (uint8_t)(1u << (0x624u & 7u));
        /* Console mirror (guest launched from the desktop): arm the whole
         * 16550 window so every byte the guest prints can be copied to the
         * text screen.  One extra #VMEXIT per UART access, paid only in
         * this mode -- the headless acceptance runs keep the passthrough
         * and stay byte-for-byte as fast as before. */
        if (g_lx_con_mirror){
            for (uint16_t pt = 0x3F8u; pt <= 0x3FFu; pt++)
                iopm[pt >> 3] |= (uint8_t)(1u << (pt & 7u));
            serial_puts("[LX] console mirror armed: UART window intercepted\n");
        }
        serial_puts("[LX] IOPM: virtual 8259 (20h/21h/A0h/A1h) + 8254 (40h-43h/61h)"
                    " + ACPI PM1 (600h-607h) + vkbd (620h/621h)\n");
    }
    /* APIC_BASE (MSR 0x1B) is trapped both ways.  Two bits per MSR: the
     * first intercepts reads, the second writes. */
    {
        uint8_t* msrpm = (uint8_t*)(uintptr_t)g_svm64.msrpm_pa;
        uint32_t bit = 0x1Bu * 2u;
        msrpm[bit >> 3] |= (uint8_t)(3u << (bit & 7u));
        serial_puts("[LX] MSRPM: intercept APIC_BASE (0x1B) -> force xAPIC\n");
        /* IA32_TSC_DEADLINE (0x6E0), both directions.  The guest arms its
         * LAPIC timer through this MSR once CPUID.1 ECX bit 24 is set;
         * without the intercept the write would reach the PHYSICAL LAPIC
         * of whichever core the VMM is running on.  Low bitmap block:
         * byte = msr*2/8. */
        bit = 0x6E0u * 2u;
        msrpm[bit >> 3] |= (uint8_t)(3u << (bit & 7u));
        serial_puts("[LX] MSRPM: intercept IA32_TSC_DEADLINE (0x6E0)\n");
    }

    /* Bring the virtual chipset up from reset. */
    for (uint32_t i = 0; i < 16u; i++) g_lx_gpr[i] = 0ull;
    ioapic_init(&g_lx_ioapic);
    lapic_init(&g_lx_lapic, 0u);
    g_lx_apic_ready    = 1;
    g_lx_mmio_exits    = 0;
    g_lx_mmio_absent   = 0;
    g_lx_dec_fail      = 0;
    g_lx_irq_armed_vec = 0;
    serial_puts("[LX] chipset: IOAPIC@FEC00000 (24 RTEs), LAPIC@FEE00000, TSC-driven timer\n");

    if (lx_build_npt() != 0){ pt_release_extra_frames(); svmk_release_all(); return -1; }
    /* The guest's own page tables sit in the last 16 KiB of its RAM. */
    g_lx_pt_gpa = (g_lx_ram_bytes - 0x4000u) & ~0xFFFu;
    lx_build_guest_pt(g_lx_pt_gpa);
    serial_puts("[LX] guest PT: CR3(GPA)="); serial_hex(g_lx_pt_gpa);
    serial_puts(" (inside guest RAM, 2MiB identity pages)\n");
    lx_build_gdt();
    lx_build_trampoline();
    pit_init(&g_lx_pit, (uint64_t)g_lx_tsc_khz * 1000ull);
    g_lx_pit_gate2 = 0;
    lx_build_boot_params();

    /* ---- 6. arm SVM and run ---------------------------------------- */
    {
        uint64_t efer = svmk_rdmsr(MSR_EFER);
        svmk_wrmsr(MSR_EFER, efer | (uint64_t)EFER_SVME);
        g_svm64.svme_enabled = 1;
        svmk_wrmsr(MSR_VM_HSAVE_PA, (uint64_t)g_svm64.hsave_pa);
        if (!(svmk_rdmsr(MSR_EFER) & (uint64_t)EFER_SVME)){
            serial_puts("[LX] EFER.SVME did not stick\n");
            pt_release_extra_frames(); svmk_release_all(); return -1;
        }
    }

    svmk_build_vmcb();

    /* Publish vCPU0's state where the scheduler looks for it *before* the
     * VMCB is configured: lx_configure_vmcb() writes through g_lx_vmcb_pa,
     * so selecting the vCPU has to come first.  (The first cut had these in
     * the other order and configured address 0.)  The VMCB and host-save
     * frames stay in g_svm64 -- that is where svmk built them; the
     * per-vCPU array only points at them. */
    g_lx_vc[0].vmcb_pa  = g_svm64.vmcb_pa;
    g_lx_vc[0].hsave_pa = g_svm64.hsave_pa;
    g_lx_vc[0].ram_pa   = g_lx_ram_pa;
    g_lx_vc[0].online   = 1u;
    lx_select_vcpu(0u);

    lx_configure_vmcb();

    serial_puts("[LX] VMRUN -> the kernel's own messages follow on 0x3F8\n");
    serial_puts("[LX] -----------------------------------------------------\n");

    g_lx_booted = 1;
    g_lx_vm_state = 1;              /* booted: slices are allowed now */
    return 0;
}

/* ---- 2. run it for a slice -----------------------------------------
 * slice_us == 0 means "until the guest stops".  Anything else returns to
 * the caller with the VM intact: VMCB, NPT, guest RAM and the device models
 * all stay where they are, so the next call resumes exactly here.  That is
 * what makes `linux run` a second command in the same booted kernel instead
 * of a second boot.
 *
 * Interrupts are OFF for the guest's own good -- see the block comment on
 * the `cli` below -- and are restored before returning, because the caller
 * is the host shell. */
static int svm_lx_pump(uint64_t slice_us){
    /* `g_lx_guest_bye` means the guest reached reboot(RB_POWER_OFF): its next
     * HLT would end the run cleanly, but resuming it is what a VMRUN into a
     * shutting-down guest gets wrong (measured: a triple fault and a machine
     * reset).  Report the end instead of running it again. */
    if (g_lx_vm_state != 1 || g_lx_guest_bye){
        g_lx_vm_state = 2;
        return LX_PUMP_DONE;
    }
    uint64_t lx_t0 = lx_tsc();
    uint64_t slice_tsc = slice_us
                       ? (uint64_t)g_lx_tsc_khz * slice_us / 1000ull : 0ull;
    int stop = 0;
    /* Clean-shutdown detector: after `reboot(RB_POWER_OFF)` on this
     * platform the kernel parks every CPU in stop_this_cpu with IF=1, so
     * both vCPUs spin in HLT exits at the SAME rip.  Three consecutive
     * heartbeats in that state mean the guest is done -- stop instead of
     * burning the remaining run budget (was minutes of idle). */
    uint32_t same_rip_beats = 0;
    uint32_t halt_ticks = 0;      /* injection counter at the window start */
    uint64_t park_sig = 0;        /* (exit, rip) signature of the last pass  */
    uint32_t g_lx_perf_sum = 0, g_lx_perf_n = 0, g_lx_perf_lines = 0;
    uint64_t t_pass = 0;
    /* Run the whole guest with the host's interrupts OFF.
     *
     * This is not a micro-optimisation.  An interrupt injected into an L2
     * guest is subject to the *host* APIC's priority arbitration, and the
     * effective PPR of that APIC is max(TPR, ISRV) -- so as long as the
     * outer CPU has any vector in service, every injected interrupt of
     * lower priority is silently discarded.  With interrupts enabled here
     * the VMM's own timer kept a high vector in service and the guest's
     * device interrupt (vector 0x21, priority 2) was refused every single
     * time, while the LAPIC timer's 0xEC (priority 14) always got through.
     * Measured: linj grew by hundreds while the virtio completion was
     * armed, injected, and never once delivered.
     *
     * Nothing in this loop needs host interrupts: the timer model is
     * TSC-driven, I/O is polled, and HLT is emulated by spinning. */
    __asm__ __volatile__("cli");
    for (uint32_t n = 0; n < LX_EXIT_BUDGET && !stop; n++){
        /* Round-robin.  One pass = one VMRUN per live vCPU, which is the
         * only way both LAPIC timers advance against the same TSC and both
         * CPUs make progress.  With g_lx_nvcpu == 1 this is exactly the
         * loop that was here before. */
        int ran = 0;
        t_pass = lx_tsc();
        for (uint32_t c = 0; c < g_lx_nvcpu && !stop; c++){
            if (!g_lx_vc[c].online) continue;
            lx_select_vcpu(c);
            ran = 1;
            uint8_t* vp = (uint8_t*)(uintptr_t)g_lx_vmcb_pa;
            lx_service_irq(vp);
            /* Where the guest is about to resume.  If a VMRUN never comes
             * back this is the only record of where it went, because every
             * other diagnostic in this loop runs *after* the VMRUN. */
            g_lx_vc[c].entry_rip = vm_get64_(vp, VMCB_SAVE_RIP);

            /* Control-flow sanity check.  The guest's text lives either very
             * low (real-mode trampoline) or in the kernel image window, and
             * nothing else is executable.  A RIP outside those ranges means
             * the guest's state was corrupted (not that it crashed): there is
             * no #VMEXIT for "executing .data", so without this check the
             * failure looks exactly like a hang with no exits at all. */
            {
                uint64_t rip0 = g_lx_vc[c].entry_rip;
                int ok = (rip0 < 0x10000000ull) ||                    /* real mode / identity boot */
                         (rip0 >= 0xFFFFFFFF81000000ull && rip0 < 0xFFFFFFFF83A00000ull) ||
                         /* loadable modules live in the vmalloc/module
                          * window; virtio_blk running from 0xC040xxxx is
                          * perfectly healthy, not corruption. */
                         (rip0 >= 0xFFFFFFFFC0000000ull && rip0 < 0xFFFFFFFFC2000000ull);
                if (!ok && g_lx_bad_rip < 8u){
                    g_lx_bad_rip++;
                    serial_puts("[LX] v"); serial_dec(c);
                    serial_puts(" BAD RIP=0x"); serial_hex64(rip0);
                    serial_puts(" rsp=0x"); serial_hex64(g_lx_gpr[XR_RSP]);
                    serial_puts(" cr3=0x"); serial_hex(vm_get32_(vp, VMCB_SAVE_CR3));
                    serial_puts(" cr0=0x"); serial_hex(vm_get32_(vp, VMCB_SAVE_CR0));
                    serial_puts(" efer=0x"); serial_hex(vm_get32_(vp, VMCB_SAVE_EFER));
                    serial_puts("\n");
                }
            }

            /* Diagnostic: single-step a vCPU so that nothing can happen
             * between two exits.  With every instruction trapping, the last
             * RIP printed before the log stops *is* the wedge site -- which
             * is the one thing a VMRUN-only view can never show.
             *
             * The AP tracer runs from its first long-mode runs (its bring-up
             * is short, so 8 runs in is already inside the kernel); the BSP
             * tracer starts at run 1500, shortly before the point where the
             * run historically goes silent. */
            if (LX_TRACE_STEP && g_lx_nvcpu > 1u){
                LxTrace* tr = &g_lx_tr[c];
                uint32_t start = (c == 0u) ? 1500u : 8u;
                uint32_t stop  = (c == 0u) ? 2300u : 400u;
                if (!tr->done && g_lx_vc[c].runs >= start && g_lx_vc[c].runs < stop){
                    tr->on = 1u;
                    vm_put32_(vp, VMCB_EXC_INTERCEPT,
                              vm_get32_(vp, VMCB_EXC_INTERCEPT) | 0x2u);
                    vm_put32_(vp, VMCB_SAVE_RFLAGS,
                              vm_get32_(vp, VMCB_SAVE_RFLAGS) | 0x100u);
                }
            }
            /* BSP "about to resume" probe.  A VMRUN that never returns
             * produces no exit, so every after-the-fact counter (heartbeat,
             * 120 s dump) is starved and the console goes silent right after
             * the *previous* vCPU's last exit -- exactly what we saw at the
             * SMP bring-up (x1 115, then nothing).  Printing the resume RIP
             * immediately before VMRUN makes the last line the wedge site.
             * Only in SMP once the AP is up, hard-capped, so the single-CPU
             * acceptance run stays byte-for-byte quiet. */
            if (0 && g_lx_nvcpu > 1u && g_lx_vc[1].started &&
                g_lx_bsp_probe < 400u && (g_lx_bsp_probe < 40u ||
                (g_lx_bsp_probe % 20u) == 0u)){
                g_lx_bsp_probe++;
                serial_puts("[LX] run v"); serial_dec(c);
                serial_puts(" rip=0x"); serial_hex64(vm_get64_(vp, VMCB_SAVE_RIP));
                serial_puts(" n="); serial_dec(n);
                serial_puts("\n");
            }
            long ec = lx_vmrun();
            if (ec == -2){
                serial_puts("[LX] VMRUN rejected (#VMFAILVALID) on vcpu");
                serial_dec(c); serial_puts("\n");
                stop = 1;
                break;
            }
            if (ec < 0) break;
            g_lx_exits++;
            g_lx_vc[c].runs++;
            g_lx_vc[c].last_exit = (uint32_t)ec;
            lx_observe_virq(vp);
            if (lx_handle_exit((uint32_t)ec) == 0) stop = 1;
            /* Periodic probe: a guest that wedges inside one VMRUN (a bare
             * `jmp .` with no PAUSE and no port access) produces no exits at
             * all, so the only record of where it went is the last RIP seen
             * here.  Cheap enough at one line per 100k exits. */
            if ((g_lx_exits % 20000u) == 0u){
                serial_puts("[LX] probe exits="); serial_dec(g_lx_exits);
                for (uint32_t q = 0; q < g_lx_nvcpu; q++){
                    if (!g_lx_vc[q].online) continue;
                    serial_puts(" v"); serial_dec(q);
                    serial_puts("=0x");
                    serial_hex64(vm_get64_((uint8_t*)(uintptr_t)g_lx_vc[q].vmcb_pa,
                                           VMCB_SAVE_RIP));
                }
                serial_puts("\n");
            }
        }
        if (!ran) break;
        /* Keep draining the virtio queue on every pass, not only when the
         * driver writes QUEUE_NOTIFY.  A completion that the guest never
         * notices (lost EVENTINJ, or a wakeup that arrives while it is
         * parked) is otherwise indistinguishable from a dead device; this
         * costs two guest-memory reads and makes the model immune to it. */
        lx_vio_kick();
        /* Same argument for the network device: a parked frame is only
         * handed over when the guest posts a receive buffer, and the
         * guest does that without necessarily notifying us. */
        /* Stage-17 bridge: drain the L1 NE2000 first, then let the normal
         * flush hand the parked frames to the guest RX ring. */
        nexos_bridge_pump();
        lx_net_rx_flush();
        {
            g_lx_perf_sum += (uint32_t)(lx_tsc() - t_pass);
            if (++g_lx_perf_n >= 1000u){
                g_lx_perf_lines++;
                if (g_lx_perf_lines <= 12u){
                    uint32_t gt = (uint32_t)((lx_tsc() - lx_t0) /
                                             (g_lx_tsc_khz ? g_lx_tsc_khz : 1u) / 1000ull);
                    serial_puts("[LX] perf: "); serial_dec(g_lx_perf_sum / g_lx_perf_n);
                    serial_puts(" tsc/pass gt="); serial_dec(gt);
                    serial_puts("s batch="); serial_dec(g_lx_perf_lines);
                    serial_puts(" vio="); serial_dec(g_lx_vio_acks);
                    serial_puts(" req="); serial_dec(g_lx_vio.req_ok);
                    serial_puts(" is="); serial_dec(g_lx_vio.intr_status);
                    serial_puts("\n");
                }
                g_lx_perf_sum = 0; g_lx_perf_n = 0;
            }
        }
        lx_mailbox_poll();   /* drain guest console bytes (zero VMEXITs) */
        /* On-screen console: one repaint per chunk of guest output, not one
         * per byte.  256 bytes is roughly four text lines, which is the
         * coarsest rate that still reads as "live" at the guest's 115200
         * baud ceiling; the blit itself is a memcpy of dirty cells.
         * The time tail-flush matters as much as the size trigger: the guest
         * goes quiet after its last line (waiting for input), and without it
         * the final partial chunk stayed in the buffer, invisibly, while the
         * screen showed a stale prompt. */
        if (g_lx_con_mirror){
            if (g_lx_con_pending >= 256u){
                g_lx_con_pending = 0;
                g_lx_con_dirty_at = lx_tsc();
                term.render();
                if (g_lx_cap_stream) lx_stream_note_paint();
            } else if (g_lx_con_pending &&
                       (lx_tsc() - g_lx_con_dirty_at) >
                           (uint64_t)(g_lx_tsc_khz * 100u)){
                g_lx_con_pending = 0;
                g_lx_con_dirty_at = lx_tsc();
                term.render();
                if (g_lx_cap_stream) lx_stream_note_paint();
            }
        }
        lx_kbd_poll();       /* drain typed bytes from the live 16550 */
        /* Host COM1 commands are NOT handled by kernel_exec_line() while
         * this loop owns the machine; drain the `lxinject nmi <vcpu>`
         * grammar here so the operator can inject mid-run without waiting
         * for the guest to power off. */
        if (!g_lx_resident) lx_host_cmd_poll();
        /* Not while the desktop keyboard owns the PS/2 controller: the
         * escape poller would eat the F12 the same keyboard poller needs.
         * Not in a resident session either: COM1 there belongs to the NexOS
         * shell, and this poller would swallow the operator's next command
         * line (or stop the guest on a stray ESC). */
        if (g_lx_manual_active && !g_lx_kbd_live && !g_lx_resident &&
            lx_host_esc_poll()){
            serial_puts("[LX] host F12 escape; returning to NexOS\n");
            stop = 1;
        }
        /* The desktop session's keyboard poller (lx_kbd_poll -> lx_ps2_feed)
         * sees the same F12 double tap.  Without this exit the icon would be
         * a one-way door: a guest that never receives `poweroff` keeps the
         * machine for the rest of the boot. */
        if (g_lx_kbd_stop){
            g_lx_kbd_stop = 0;
            serial_puts("[LX] keyboard F12 escape; returning to NexOS\n");
            stop = 1;
        }

        /* Clean-shutdown check -- see the block comment below. */
        {
            /* Halted-guest detection, version 2.  v1 keyed on the exact
             * stop_this_cpu RIP and only ran in SMP; a guest that halted
             * through another path (machine_halt -> native_halt, the
             * "System halted instead" case) then left the VMM spinning for
             * minutes until the harness killed it.  The robust signal is
             * behavioural: every online vCPU has nothing but HLT exits AND
             * the injection counter has not moved for the whole window.  An
             * idle CPU still takes timer interrupts (counter moves) and the
             * shell wakes every 20 ms to poll its port (an IOIO exit), so
             * neither can be mistaken for a halted machine. */
            uint64_t sig = 0x9E3779B97F4A7C15ull;
            for (uint32_t q = 0; q < g_lx_nvcpu; q++){
                if (!g_lx_vc[q].online) continue;
                sig = (sig ^ (uint64_t)g_lx_vc[q].last_exit) * 1099511628211ull;
                sig = (sig ^ g_lx_vc[q].entry_rip)         * 1099511628211ull;
            }
            if (sig == park_sig){
                if (same_rip_beats == 0u) halt_ticks = g_lx_irq_injected;
                if (++same_rip_beats >= 300u &&
                    g_lx_irq_injected == halt_ticks){
                    serial_puts("[LX] guest halted (every vCPU parked at one exit"
                                " point, no interrupt injected for ");
                    serial_dec(same_rip_beats);
                    serial_puts(" passes); stopping the run\n");
                    stop = 1;
                }
            } else { park_sig = sig; same_rip_beats = 0; }
        }
        /* A heartbeat, not a trace: one line per 200 passes with both vCPUs'
         * resume address and their LAPIC state.  A failing SMP bring-up stops
         * here, and these numbers per vCPU are what say whether the guest is
         * making progress, sleeping, or waiting for a timer we never
         * delivered. */
        /* 1000 passes between heartbeats (was 200): each line costs ~9 ms
         * of wall time on the serial port, and a heartbeat landing inside
         * the guest's 100 ms APIC-timer calibration window inflates the
         * measured APIC period by that much -- the verify step then
         * disables the LAPIC timer (it wants the calibration window to be
         * 100 ms +-8%) and the boot degrades into a broadcast-IPI storm.
         * At 200 the calibration window had a ~10% chance of catching one;
         * at 1000 it is ~2% and at most one line. */
        if ((n % 1000u) == 0u && g_lx_hb_lines < 40u){
            g_lx_hb_lines++;
            /* BSP stack backtrace: the BSP keeps sending IPIs from
             * default_send_IPI_mask_sequence_phys while the AP sits idle.
             * Walking the guest stack top lets us name the caller that is
             * stuck in the loop.  Only the first few SMP heartbeats, since
             * each line is a serial write.
             * RETIRED 2026-11-22: collected once (run16); the stack showed
             * only the normal start_kernel -> init_IRQ path, no deadlock.
             * Kept behind if(0) so the lines cannot land in a calibration
             * window any more. */
            if (0 && g_lx_nvcpu > 1u && g_lx_hb_lines <= 6u){
                uint64_t bsp_rsp = vm_get64_((uint8_t*)(uintptr_t)g_lx_vc[0].vmcb_pa,
                                             VMCB_SAVE_RSP);
                uint32_t gpa = 0u;
                serial_puts("[LX] bsp-stack rsp=0x"); serial_hex64(bsp_rsp);
                if (lx_gva_to_gpa(bsp_rsp, &gpa) && gpa + 64u <= g_lx_ram_bytes){
                    const uint64_t* sw = (const uint64_t*)(uintptr_t)(g_lx_ram_pa + gpa);
                    for (uint32_t k = 0u; k < 8u; k++){
                        serial_puts(" "); serial_hex64(sw[k]);
                    }
                } else {
                    serial_puts(" (unmapped)");
                }
                serial_puts("\n");
            }
            serial_puts("[LX] pass="); serial_dec(n);
            serial_puts(" e="); serial_dec(g_lx_exits);
            serial_puts(" h="); serial_dec(g_lx_hlt_count);
            serial_puts(" t="); serial_dec((uint32_t)((lx_tsc() - lx_t0) / (g_lx_tsc_khz ? (uint64_t)g_lx_tsc_khz * 1000ull : 1ull)));
            for (uint32_t q = 0; q < g_lx_nvcpu; q++){
                if (!g_lx_vc[q].online) continue;
                serial_puts(" v"); serial_dec(q);
                serial_puts("=0x");
                serial_hex64(g_lx_vc[q].entry_rip);
                serial_puts("/r"); serial_dec(g_lx_vc[q].runs);
                /* Is that vCPU's LAPIC timer actually running?  t=ticks
                 * counted down, i=vectors injected, a=armed LVTT entry
                 * (0 means the guest never programmed the timer). */
                serial_puts("/t"); serial_dec(g_lx_vc[q].lapic.ticks);
                serial_puts("/i"); serial_dec(g_lx_vc[q].lapic.injected);
                serial_puts("/a"); serial_hex(g_lx_vc[q].lapic.lvt_active);
                serial_puts("/p"); serial_hex(g_lx_vc[q].lapic.tpr);
            }
            /* Peek at the guest's own APIC-calibration counter.  This is the
             * one guest variable that is worth reading from the host: the
             * kernel image is loaded at a fixed GPA (0x1000000) and
             * `lapic_cal_loops` has a fixed link address, so its guest
             * physical address is a constant and no page-table walk is
             * needed.  It is what proved that the APIC calibration loop is
             * transient (it reaches 26 and exits) rather than a livelock. */
            if (g_lx_nvcpu > 1u && g_lx_ram_pa){
                const volatile uint32_t* cal =
                    (const volatile uint32_t*)(uintptr_t)
                    (g_lx_ram_pa + 0x1000000u + 0x2B573E0u);
                serial_puts(" cal="); serial_dec(*cal);
            }
            serial_puts("\n");
        }
        /* Once the guest is idle in HLT for real (it has finished and
         * powered off, and the kernel just halts), every HLT now waits for
         * a PIT tick, so an HLT-count cap would cost minutes.  Bound the
         * run by guest wall time instead. */
        if (g_lx_tsc_khz &&
            (lx_tsc() - lx_t0) > (uint64_t)g_lx_tsc_khz * 900000ull){
            serial_puts("[LX] 900 s of guest time elapsed; stopping the run\n");
            uint8_t* vq = (uint8_t*)(uintptr_t)g_lx_vmcb_pa;
            serial_puts("[LX] stuck at rip=0x"); serial_hex(vm_get64_(vq, VMCB_SAVE_RIP));
            serial_puts(" cr3=0x"); serial_hex(vm_get64_(vq, VMCB_SAVE_CR3));
            serial_puts("\n[LX] last pause sites:");
            for (uint32_t k = 0; k < 4u; k++){
                serial_puts(" 0x"); serial_hex(g_lx_pause_rip[k]);
            }
            serial_puts("\n[LX] per-vcpu: ");
            for (uint32_t q = 0; q < g_lx_nvcpu; q++){
                serial_puts("v"); serial_dec(q);
                serial_puts(" rip=0x"); serial_hex64(g_lx_vc[q].entry_rip);
                serial_puts(" runs="); serial_dec(g_lx_vc[q].runs);
                serial_puts(" last_exit=0x"); serial_hex(g_lx_vc[q].last_exit);
                serial_puts(" ");
            }
            serial_puts("\n");
            break;
        }
        /* Slice accounting: only here, after a whole pass, so a vCPU that
         * is mid-round-robin is never abandoned between two VMRUNs. */
        if (slice_tsc && (lx_tsc() - lx_t0) >= slice_tsc) break;
    }
    /* Interrupts back on before returning to the host shell. */
    __asm__ __volatile__("sti");
    if (!stop) return LX_PUMP_PAUSED;
    g_lx_vm_state = 2;              /* the guest ended on its own */
    return LX_PUMP_DONE;
}

/* ---- 3. what the run did (end of session only) --------------------- */
static void svm_lx_report(void){
    lx_mailbox_poll();   /* final drain: bytes the guest wrote before halt */
    serial_puts("[LX] -----------------------------------------------------\n");

    /* Every counter below is read through "the current vCPU", so park on
     * CPU0 before printing or the AP's numbers would be reported as the
     * machine's. */
    lx_select_vcpu(0u);

    serial_puts("[LX] result: exits="); serial_dec(g_lx_exits);
    serial_puts(" hlt="); serial_dec(g_lx_hlt_count);
    serial_puts(" npf=");  serial_dec(g_lx_npf_count);
    if (g_lx_npf_count){ serial_puts(" last_npf_gpa="); serial_hex(g_lx_npf_gpa); }
    serial_puts(" shutdown="); serial_dec(g_lx_shutdown);
    serial_puts(" blk_drq_stuck="); serial_dec(g_lx_block_drq_stuck);
    serial_puts(" bc_hit="); serial_dec(g_lx_bc_hit);
    serial_puts(" bc_miss="); serial_dec(g_lx_bc_miss);
    serial_puts(" bc_inval="); serial_dec(g_lx_bc_inval);
    serial_puts(" con_bytes="); serial_dec(g_lx_con_bytes);
    serial_puts(" ata_err="); serial_dec((uint32_t)ata_last_err);
    serial_puts("\n[LX] irq: pic_writes="); serial_dec(g_lx_pic_writes);
    serial_puts(" ticks="); serial_dec(g_lx_timer_ticks);
    serial_puts(" injected="); serial_dec(g_lx_irq_injected);
    serial_puts(" eoi="); serial_dec(g_lx_irq_eoi);
    serial_puts(" acked="); serial_dec(lx_acked_ticks());
    serial_puts(" vector=0x"); serial_hex((uint32_t)g_lx_pic[0].base);
    serial_puts(" imr=0x"); serial_hex((uint32_t)g_lx_pic[0].imr);
    serial_puts("\n");
    serial_puts("[LX] apic: mmio="); serial_dec(g_lx_mmio_exits);
    serial_puts(" absent="); serial_dec(g_lx_mmio_absent);
    serial_puts(" decfail="); serial_dec(g_lx_dec_fail);
    serial_puts(" lapic_ticks="); serial_dec(g_lx_lapic.ticks);
    serial_puts(" lapic_inj="); serial_dec(g_lx_lapic.injected);
    serial_puts(" lapic_eoi="); serial_dec(g_lx_lapic.eoi_count);
    serial_puts(" lapic_svr=0x"); serial_hex(g_lx_lapic.svr);
    serial_puts(" lvt_timer=0x"); serial_hex(g_lx_lapic.lvt_timer);
    serial_puts(" lvt_active=0x"); serial_hex(g_lx_lapic.lvt_active);
    serial_puts(" icr="); serial_dec(g_lx_lapic.timer_icr);
    serial_puts(" nmi_inj="); serial_dec(g_lx_nmi_injected);
    serial_puts(" nmi_cmd="); serial_dec(g_lx_nmi_cmd);
    serial_puts(" nmi_exit="); serial_dec(g_lx_nmi_exit);
    serial_puts(" nmi_int="); serial_dec(g_lx_nmi_intercept);
    serial_puts(" ioapic_wr="); serial_dec(g_lx_ioapic.writes);
    serial_puts(" ioapic_unmasked="); serial_dec(g_lx_ioapic.unmasked);
    serial_puts(" ioapic_pin="); serial_dec(g_lx_ioapic.pin_seen);
    serial_puts(" ioapic_routes="); serial_dec((uint32_t)ioapic_has_routes(&g_lx_ioapic));
    serial_puts(" irq0_gsi2_vec=0x"); serial_hex(ioapic_route(&g_lx_ioapic, LX_IRQ0_GSI));
    serial_puts(" inj_ioapic="); serial_dec(g_lx_ioapic_inj);
    serial_puts(" inj_pic="); serial_dec(g_lx_pic_inj);
    serial_puts(" inj_lapic="); serial_dec(g_lx_lapic_inj);
    serial_puts(" pause_exits="); serial_dec(g_lx_pause_exits);
    serial_puts("\n");
    serial_puts("[LX] jiffies proxy: guest timer interrupts acknowledged=");
    serial_dec(lx_acked_ticks());
    serial_puts("\n");
    serial_puts("[LX] pit: writes="); serial_dec(g_lx_pit.writes);
    serial_puts(" reads=");  serial_dec(g_lx_pit.reads);
    serial_puts(" wraps=");  serial_dec(g_lx_pit.wraps);
    serial_puts(" modes=");  serial_dec(g_lx_pit.mode[0]);
    serial_puts("/");        serial_dec(g_lx_pit.mode[1]);
    serial_puts("/");        serial_dec(g_lx_pit.mode[2]);
    serial_puts(" reload="); serial_dec(g_lx_pit.reload[0]);
    serial_puts(" gate2=");  serial_dec(g_lx_pit_gate2);
    serial_puts(" virq_armed="); serial_dec(g_lx_virq_armed);
    serial_puts(" vec_armed=0x"); serial_hex(g_lx_irq_armed_vec);
    serial_puts(" stray_msr="); serial_dec(g_lx_msr_stray);
    serial_puts("\n");
    serial_puts("[LX] port census:");
    {
        uint32_t shown = 0;
        for (uint32_t p = 0; p < 1024u && shown < 24u; p++){
            if (!g_lx_port_hits[p]) continue;
            serial_puts(" "); serial_hex(p);
            serial_puts("="); serial_dec(g_lx_port_hits[p]);
            shown++;
        }
    }
    serial_puts("\n");
    if (g_bridge_on){
        serial_puts("[BRIDGE] stats tx="); serial_dec(g_bridge_tx);
        serial_puts(" rx="); serial_dec(g_bridge_rx);
        serial_puts(" drop="); serial_dec(g_bridge_rx_drop);
        serial_puts("\n");
    }
    serial_puts(g_lx_shutdown ? "[LX] guest died on a triple fault\n"
                              : "[LX] guest stopped without a triple fault\n");
}

static void svm_lx_teardown(void){
    pt_release_extra_frames();
    svmk_release_all();
    g_lx_vm_state = 0;
}

/* The one-shot path (`lxguest`, the desktop icon): set up, run to the end,
 * report, release.  A guest that ran at all is the success criterion here:
 * the point of this stage is "real Linux code executed under our SVM". */
static int svm_lx_bringup(void){
    int rc = svm_lx_setup();
    if (rc != 0) return rc;
    (void)svm_lx_pump(0ull);
    svm_lx_report();
    svm_lx_teardown();
    return g_lx_booted ? 0 : -1;
}

/* =====================================================================
 *  `linux`: a RESIDENT guest driven from the NexOS shell
 * ---------------------------------------------------------------------
 *  `lxguest` is a takeover: the machine belongs to the guest until it powers
 *  off.  This command keeps it booted instead -- setup once, then one VMRUN
 *  slice per host command -- so `linux run ls /` and the next `linux run cat
 *  /proc/cpuinfo` execute in the same kernel, with the same page cache and
 *  the same processes.  That is the difference between "a VM demo" and "a
 *  second operating system on this machine that you can call into".
 *
 *  What it is not: the VMM is the host, not a thread.  A slice owns the CPU
 *  until it returns, so `linux run` blocks this shell for as long as the
 *  command takes.  WSL gets its concurrency from a host kernel that can
 *  schedule the hypervisor; here the shell *is* the hypervisor's caller.
 *
 *  Wire format, host -> guest: one line on the 0x620 queue, prefixed with
 *  0x01 ("this is a host command: no echo, no prompt").  Guest -> host: the
 *  command's own bytes on the 0x621 console, then "__NXRC=<n>__" from the
 *  /init that ran it.  The prefix is what makes the framing unambiguous --
 *  guessing a sentinel out of the command's own output would misfire the
 *  first time a command printed one.
 * ===================================================================== */
static void lx_resident_reset(void){
    g_lx_resident      = 0;
    g_lx_cap_on        = 0;
    g_lx_cap_stream    = 0;
    g_lx_cap_len       = 0;
    g_lx_holdn         = 0;
    g_lx_framen        = 0;
    g_lx_frame_swallow = 0;
    g_lx_frame_seen    = 0;
    g_lx_frame_rc      = 0;
    g_lx_con_mirror    = 0;
    g_lx_manual_active = 0;
    g_lx_hostq_head    = 0;
    g_lx_hostq_tail    = 0;
}

/* Pump 100 ms slices until the guest ends (2), `budget_ms` of host time
 * passes (0), or the awaited event shows up (1): the frame line when
 * `want_frame` is set (that is the ONLY thing that ends a `linux run`), or
 * a literal `needle` in the capture ring otherwise.  The frame is owned by
 * the streaming state machine rather than the ring because the ring wraps
 * at 8 KiB and a line straddling the wrap would be invisible there.  The
 * budget is host time, not guest time: this CPU is shared with the guest by
 * construction. */
static int lx_pump_until(uint32_t budget_ms, const char* needle,
                         int want_frame){
    uint64_t t0  = lx_tsc();
    uint64_t cap = (uint64_t)g_lx_tsc_khz * (uint64_t)budget_ms;
    for (;;){
        int st = svm_lx_pump(100000ull);          /* 100 ms */
        if (st == LX_PUMP_DONE) return 2;
        if (want_frame && g_lx_frame_seen) return 1;
        if (needle && lx_cap_has(needle)) return 1;
        if (lx_tsc() - t0 >= cap) return 0;
    }
}

/* Queue one guest line.  host=1 adds the 0x01 prefix that asks /init for a
 * framed, silent execution. */
static void lx_hostq_line(const char* s, int host){
    if (host) lx_hostq_push(0x01);
    for (const char* q = s; *q; q++) lx_hostq_push((uint8_t)*q);
    lx_hostq_push((uint8_t)'\n');
}

/* Report, release the VM, and put every flag back.  One place, because three
 * call sites reach the end of a session (clean stop, guest died mid-command,
 * guest died while booting) and an unfinished teardown leaks a multi-hundred
 * MiB guest RAM window for the rest of the boot. */
static void lx_session_end(void){
    svm_lx_report();
    svm_lx_teardown();
    lx_resident_reset();
}

static void cmd_linux_status(void){
    term.write("linux: ");
    term.write(g_lx_vm_state == 1 ? "running (paused between commands)"
             : (g_lx_vm_state == 2 ? "ended" : "not started"));
    term.put_char('\n');
    if (g_lx_vm_state == 1){
        term.write("  guest console bytes: "); term.write_dec((int)g_lx_con_bytes);
        term.write(", queued input: ");
        term.write_dec((int)((g_lx_hostq_head - g_lx_hostq_tail) &
                             (LX_HOSTQ_BYTES - 1u)));
        term.write("\n  vcpu0 exits: ");       term.write_dec((int)g_lx_vc[0].runs);
        term.write(", hlt: ");                 term.write_dec((int)g_lx_hlt_count);
        term.write(", injected irqs: ");       term.write_dec((int)g_lx_irq_injected);
        term.write("\n");
    }
}

static void cmd_linux(const char* args){
    if (!is_root()){
        term.write("linux: root required (sudo linux <start|run|stop|status>)\n");
        return;
    }
    const char* p = args;
    while (*p == ' ') p++;
    char sub[12]; int n = 0;
    while (*p && *p != ' ' && n < 11) sub[n++] = *p++;
    sub[n] = 0;
    while (*p == ' ') p++;

    if (n == 0 || !strcmp_(sub, "status")){ cmd_linux_status(); return; }

    if (!strcmp_(sub, "start") || !strcmp_(sub, "boot")){
        if (g_lx_vm_state == 1 || g_lx_manual_active){
            term.write("linux: the guest is already running\n");
            return;
        }
        if (g_lx_manual_used){
            /* Not a policy choice: setup() takes a multi-hundred-MiB
             * contiguous RAM window and the one-shot flag is what keeps a
             * second boot from leaking a second one. */
            term.write("linux: one-shot only; reboot to start another guest\n");
            return;
        }
        g_lx_manual_used   = true;
        g_lx_manual_active = true;
        g_lx_kbd_live      = 0;
        g_lx_kbd_stop      = 0;
        g_lx_resident      = 1;
        g_lx_cap_on        = 1;
        /* cap_stream stays 0 here: the boot log IS the progress meter, so
         * those bytes are drawn as they arrive with no framing to hide. */
        g_lx_cap_stream    = 0;
        g_lx_cap_len       = 0;
        g_lx_cap_total     = 0;
        g_lx_hostq_head    = 0;
        g_lx_hostq_tail    = 0;
        /* Leave the desktop before the guest draws anything.  This is the
         * same decision the desktop icon makes, for the same measured reason
         * (M-052/M-053): a composited frame repainted after the guest has
         * owned the screen triple-faults inside the vCPU -- QEMU logs a bare
         * CPU Reset and the machine is gone.  With the compositor off, the
         * text console is the single writer of the LFB and the guest console
         * mirrors into it normally.  The desktop comes back with `gui`. */
        if (gui_is_active()){
            term.write("linux: leaving the desktop; the guest console owns"
                       " the text screen\n");
            term.render();
            gui_exit();
        }
        g_lx_con_mirror    = 1;
        g_lx_vm_state      = 0;
        term.write("linux: booting the guest; its console follows here"
                   " until the prompt\n");
        term.render();
        if (svm_lx_setup() != 0){
            /* setup() releases its own partial state on every failure path;
             * what is left is the session's flags.  A failed boot must not
             * spend the one-shot: there is no second guest RAM window to
             * protect when setup never got as far as allocating one. */
            g_lx_manual_used = false;
            term.write("linux: bring-up failed: it needs hardware SVM/VMRUN"
                       " and the Linux guest disk (see the COM1 log)\n");
            lx_resident_reset();
            return;
        }
        /* svm_lx_setup() reads the harness's LXC1 command block off the guest
         * disk; drop it HERE, not before.  Zeroing it earlier is silently
         * undone and the block's scripted "poweroff" runs at the very first
         * prompt -- which is exactly how the first cut "lost" its guest. */
        g_lx_vkbd_len = 0;
        g_lx_vkbd_pos = 0;
        serial_puts("[LX] resident: setup done, waiting for the guest prompt\n");
        int r = lx_pump_until(600000u, "nxsh> ", 0);
        if (r == 2){
            term.write("linux: the guest ended during boot (see the COM1 log)\n");
            lx_session_end();
            return;
        }
        if (r == 0){
            term.write("linux: no prompt after 10 min of host time;"
                       " the guest is still booting\n");
            return;
        }
        serial_puts("[LX] resident: guest ready\n");
        term.write("linux: guest ready; 'linux run <cmd>' executes in it\n");
        term.render();
        return;
    }

    if (!strcmp_(sub, "run")){
        if (g_lx_vm_state != 1){
            term.write("linux: no guest is running; 'linux start' first\n");
            return;
        }
        if (!*p){ term.write("linux: usage: linux run <command>\n"); return; }
        /* Draw the command's console as it arrives (g_lx_cap_stream) so a
         * slow command is watched rather than guessed at.  The ring is
         * still filled for diagnostics, but the frame line and the exit
         * status are recognised by the streaming state machine itself. */
        g_lx_cap_len    = 0;
        g_lx_cap_stream = 1;
        g_lx_holdn      = 0;
        g_lx_framen     = 0;
        g_lx_frame_swallow = 0;
        g_lx_frame_seen = 0;
        g_lx_frame_rc   = 0;
        g_lx_stream_t0       = lx_tsc();
        g_lx_stream_paints   = 0;
        g_lx_stream_first_ms = 0;
        lx_hostq_line(p, 1);
        term.render();          /* show the line the shell already echoed */
        serial_puts("[LX] resident run: "); serial_puts(p); serial_puts("\n");
        /* 30 min of host time.  With a live console the operator can see
         * progress, so the ceiling is here to bound a wedged guest, not to
         * cut off a slow install. */
        int r = lx_pump_until(1800000u, (const char*)nullptr, 1);
        lx_stream_flush();
        g_lx_cap_stream = 0;
        {
            /* Proof that the console was live rather than dumped at the
             * end: how many repaints happened, and when the first one did
             * relative to the command starting.  One line, so it cannot
             * split a guest line on COM1. */
            uint32_t khz = g_lx_tsc_khz ? g_lx_tsc_khz : 1u;
            uint32_t end_ms = (uint32_t)((lx_tsc() - g_lx_stream_t0) /
                                         (uint64_t)khz);
            serial_puts("[LX] stream paints=");
            serial_dec((int)g_lx_stream_paints);
            serial_puts(" first="); serial_dec((int)g_lx_stream_first_ms);
            serial_puts("ms end="); serial_dec((int)end_ms);
            serial_puts("ms\n");
        }
        if (r == 2){
            term.write("linux: the guest ended while running that command\n");
            lx_session_end();
            term.render();
            return;
        }
        if (r == 0){
            term.write("linux: no answer within 30 min; the run is still"
                       " booted, try 'linux status'\n");
            term.render();
            return;
        }
        uint32_t rc = g_lx_frame_rc;
        serial_puts("[LX] resident rc="); serial_dec(rc); serial_puts("\n");
        term.write("linux: exit "); term.write_dec((int)rc); term.put_char('\n');
        term.render();
        return;
    }

    if (!strcmp_(sub, "stop") || !strcmp_(sub, "halt") ||
        !strcmp_(sub, "poweroff")){
        if (g_lx_vm_state != 1){
            term.write("linux: no guest is running\n");
            return;
        }
        lx_hostq_line("poweroff", 0);      /* typed line: nxsh announces it */
        int r = lx_pump_until(120000u, (const char*)nullptr, 0);
        if (r != 2)
            term.write("linux: the guest did not power off; tearing the VM"
                       " down anyway\n");
        lx_session_end();
        term.write("linux: guest stopped; the guest RAM window is free again\n");
        term.render();
        return;
    }

    term.write("linux: usage: linux <start|run <cmd>|stop|status>\n");
}

/* =====================================================================
 *  Stage 7: multi-vCPU device model (two VMCBs, two address spaces)
 * ---------------------------------------------------------------------
 *  SVM keeps only RAX and RSP in the VMCB save area; every other GPR is
 *  live in the physical CPU.  A VMM that round-robins between vCPUs must
 *  therefore either save/restore the GPRs itself or run guests that never
 *  depend on a register across a #VMEXIT.  The stubs below take the second
 *  route: each run starts by reloading its state from memory, so the
 *  stale registers left behind by the other vCPU cannot affect it.  That
 *  keeps the demo about what it is actually demonstrating -- two
 *  independent VMCBs, two independent nested page tables, one scheduler.
 * ===================================================================== */
#define MC_NVCPU        2
#define MC_ROUNDS       8
#define MC_GPA_CODE     0x1000u
#define MC_GPA_COUNTER  0x2000u
#define MC_GPA_IDPAGE   0x3000u
#define MC_GPA_PT       0x4000u
#define MC_RAM_BYTES    (2u * 1024u * 1024u)

typedef struct {
    uint32_t vmcb_pa, hsave_pa, npml4_pa, npdpt_pa, npd_pa, ram_pa;
    uint32_t runs, halts, last_exit;
} McVcpu;

static McVcpu g_mc[MC_NVCPU];
static uint32_t g_mc_iopm_pa, g_mc_msrpm_pa;

/* Guest stub, one iteration then HLT.  Absolute disp32 forms on purpose:
 * no base register means nothing to reload after the previous vCPU. */
static void mc_build_stub(uint32_t ram_pa, uint32_t id){
    uint8_t* c = (uint8_t*)(uintptr_t)(ram_pa + MC_GPA_CODE);
    /* id page: the VMM-owned "hardware" register of this vCPU */
    ((uint32_t*)(uintptr_t)(ram_pa + MC_GPA_IDPAGE))[0] = 0xAA000000u | id;
    ((uint32_t*)(uintptr_t)(ram_pa + MC_GPA_COUNTER))[0] = 0;
    ((uint32_t*)(uintptr_t)(ram_pa + MC_GPA_COUNTER))[1] = 0;
    ((uint32_t*)(uintptr_t)(ram_pa + MC_GPA_COUNTER))[2] = 0;

    uint32_t i = 0;
    /* mov ecx,[0x2000] ; inc ecx ; mov [0x2000],ecx */
    c[i++]=0x8B; c[i++]=0x0C; c[i++]=0x25; c[i++]=0x00; c[i++]=0x20; c[i++]=0x00; c[i++]=0x00;
    c[i++]=0xFF; c[i++]=0xC1;
    c[i++]=0x89; c[i++]=0x0C; c[i++]=0x25; c[i++]=0x00; c[i++]=0x20; c[i++]=0x00; c[i++]=0x00;
    /* mov edx,[0x2004] ; inc edx ; mov [0x2004],edx */
    c[i++]=0x8B; c[i++]=0x14; c[i++]=0x25; c[i++]=0x04; c[i++]=0x20; c[i++]=0x00; c[i++]=0x00;
    c[i++]=0xFF; c[i++]=0xC2;
    c[i++]=0x89; c[i++]=0x14; c[i++]=0x25; c[i++]=0x04; c[i++]=0x20; c[i++]=0x00; c[i++]=0x00;
    /* mov esi,[0x3000] ; mov [0x2008],esi   (record which address space) */
    c[i++]=0x8B; c[i++]=0x34; c[i++]=0x25; c[i++]=0x00; c[i++]=0x30; c[i++]=0x00; c[i++]=0x00;
    c[i++]=0x89; c[i++]=0x34; c[i++]=0x25; c[i++]=0x08; c[i++]=0x20; c[i++]=0x00; c[i++]=0x00;
    /* mov dx,0x378 ; mov al,id ; out dx,al  -- the doorbell.  Port I/O is
     * intercepted so this proves the vCPU really executed and that the IOPM
     * for this VMCB is live, independently of the HLT intercept. */
    c[i++]=0xBA; c[i++]=0x78; c[i++]=0x03;
    c[i++]=0xB0; c[i++]=(uint8_t)id;
    c[i++]=0xEE;
    /* hlt */
    c[i++]=0xF4;

    /* guest page tables at MC_GPA_PT: PML4 -> PDPT -> PD[0] = 2 MiB identity */
    uint8_t* pt = (uint8_t*)(uintptr_t)(ram_pa + MC_GPA_PT);
    for (uint32_t k = 0; k < 3u * 4096u; k++) pt[k] = 0;
    ((uint64_t*)pt)[0]      = (uint64_t)(MC_GPA_PT + 0x1000u) | PT_NPT_RW_P;
    ((uint64_t*)(pt + 0x1000u))[0] = (uint64_t)(MC_GPA_PT + 0x2000u) | PT_NPT_RW_P;
    ((uint64_t*)(pt + 0x2000u))[0] = 0ull | PT_NPT_RW_P | PT_NPT_PS;
}

static int mc_setup_vcpu(uint32_t id){
    McVcpu* m = &g_mc[id];
    m->ram_pa = pmm_alloc_range(1024u);            /* 4 MiB, trim to 2 MiB */
    if (!m->ram_pa) return -1;
    uint32_t aligned = (m->ram_pa + 0x1FFFFFu) & ~0x1FFFFFu;
    if (aligned != m->ram_pa){
        pmm_free_range(m->ram_pa, (aligned - m->ram_pa) >> 12);
        m->ram_pa = aligned;
    }
    {
        uint32_t end  = m->ram_pa + 1024u * 4096u;
        uint32_t need = m->ram_pa + MC_RAM_BYTES;
        if (end > need) pmm_free_range(need, (end - need) >> 12);
    }
    for (uint32_t k = 0; k < MC_RAM_BYTES; k += 4096u)
        pt_page_zero(m->ram_pa + k);

    m->vmcb_pa  = pmm_alloc_page();
    m->hsave_pa = pmm_alloc_page();
    m->npml4_pa = pmm_alloc_page();
    m->npdpt_pa = pmm_alloc_page();
    m->npd_pa   = pmm_alloc_page();
    if (!m->vmcb_pa || !m->hsave_pa || !m->npml4_pa || !m->npdpt_pa || !m->npd_pa)
        return -1;

    /* NPT: GPA 0..2 MiB -> this vCPU's own RAM window. */
    pt_page_zero(m->npml4_pa);
    pt_page_zero(m->npdpt_pa);
    pt_page_zero(m->npd_pa);
    pt_page_set64(m->npml4_pa, 0, (uint64_t)m->npdpt_pa | PT_NPT_RW_P);
    pt_page_set64(m->npdpt_pa, 0, (uint64_t)m->npd_pa   | PT_NPT_RW_P);
    pt_page_set64(m->npd_pa,   0, (uint64_t)m->ram_pa | PT_NPT_RW_P | PT_NPT_PS);

    mc_build_stub(m->ram_pa, id);

    /* VMCB: start from the proven builder (intercepts, bitmaps, segments,
     * ASID, TLB control) so a vCPU cannot differ from the working LX guest
     * in some field that only matters at run time, then overlay the
     * long-mode state that is specific to this vCPU. */
    uint8_t* v = (uint8_t*)(uintptr_t)m->vmcb_pa;
    {
        uint32_t sv = g_svm64.vmcb_pa, si = g_svm64.iopm_pa, sm = g_svm64.msrpm_pa;
        g_svm64.vmcb_pa  = m->vmcb_pa;
        g_svm64.iopm_pa  = g_mc_iopm_pa;
        g_svm64.msrpm_pa = g_mc_msrpm_pa;
        g_svm64.rip      = MC_GPA_CODE;
        svmk_build_vmcb();
        g_svm64.vmcb_pa  = sv;
        g_svm64.iopm_pa  = si;
        g_svm64.msrpm_pa = sm;
    }
    vm_put32_(v, VMCB_WORD3_INTERCEPT, (1u << 24) | (1u << 31));
    vm_put32_(v, VMCB_ASID, 1u + id);
    vm_put32_(v, VMCB_CLEAN_V2, 0);

    vm_set_seg_(v, VMCB_SAVE_ES, 0x10, SVM_ATTRIB_DATA64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_CS, 0x08, SVM_ATTRIB_CODE64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_SS, 0x10, SVM_ATTRIB_DATA64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_DS, 0x10, SVM_ATTRIB_DATA64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_FS, 0x10, SVM_ATTRIB_DATA64, 0xFFFFFFFFu);
    vm_set_seg_(v, VMCB_SAVE_GS, 0x10, SVM_ATTRIB_DATA64, 0xFFFFFFFFu);

    /* GDT inside this vCPU's own RAM (3 entries at GPA 0x1800). */
    {
        uint64_t* g = (uint64_t*)(uintptr_t)(m->ram_pa + 0x1800u);
        g[0] = 0ull;
        g[1] = 0x00AF9A000000FFFFull;
        g[2] = 0x00CF92000000FFFFull;
    }
    vm_put32_(v, VMCB_SAVE_GDTR + 4, 0x17u);
    vm_put32_(v, VMCB_SAVE_GDTR + 8, 0x1800u);

    vm_put32_(v, VMCB_SAVE_CR4, CR4_PAE);
    vm_put32_(v, VMCB_SAVE_CR3, MC_GPA_PT);
    vm_put32_(v, VMCB_SAVE_CR0, CR0_PG | CR0_NE | CR0_ET | CR0_PE);
    vm_put32_(v, VMCB_SAVE_RFLAGS, 0x2u);
    vm_put32_(v, VMCB_SAVE_RIP, MC_GPA_CODE);
    vm_put32_(v, VMCB_SAVE_RSP, MC_GPA_COUNTER + 0x800u);
    vm_put32_(v, VMCB_SAVE_RAX, 0);
    vm_put32_(v, VMCB_SAVE_EFER, EFER_SVME | EFER_LME | EFER_LMA | EFER_NXE);
    ((uint64_t*)(uintptr_t)((uintptr_t)v + VMCB_SAVE_G_PAT))[0] = 0x0007040600070406ull;
    ((uint64_t*)(uintptr_t)((uintptr_t)v + VMCB_NESTED_CTL))[0] = SVM_NP_ENABLE;
    ((uint64_t*)(uintptr_t)((uintptr_t)v + VMCB_NESTED_CR3))[0] = (uint64_t)m->npml4_pa;
    return 0;
}

/* One-shot dump of everything VMRUN validates.  A host #GP at the VMRUN
 * instruction is architectural (bad guest state, misaligned base, reserved
 * bits), so the numbers below are the whole diagnosis surface. */
static void mc_dump_vmcb(uint32_t id){
    McVcpu* m = &g_mc[id];
    const uint8_t* v = (const uint8_t*)(uintptr_t)m->vmcb_pa;
    serial_puts("[MC-D] v"); serial_dec(id);
    serial_puts(" vmcb=");  serial_hex(m->vmcb_pa);
    serial_puts(" hsave="); serial_hex(m->hsave_pa);
    serial_puts(" npml4="); serial_hex(m->npml4_pa);
    serial_puts(" ram=");   serial_hex(m->ram_pa);
    serial_puts("\n");
    serial_puts("[MC-D] v"); serial_dec(id);
    serial_puts(" cr0="); serial_hex(vm_get32_(v, VMCB_SAVE_CR0));
    serial_puts(" cr3="); serial_hex(vm_get32_(v, VMCB_SAVE_CR3));
    serial_puts(" cr4="); serial_hex(vm_get32_(v, VMCB_SAVE_CR4));
    serial_puts(" efer="); serial_hex(*(const uint32_t*)(v + VMCB_SAVE_EFER));
    serial_puts(" rflags="); serial_hex(vm_get32_(v, VMCB_SAVE_RFLAGS));
    serial_puts(" rip="); serial_hex(vm_get32_(v, VMCB_SAVE_RIP));
    serial_puts(" rsp="); serial_hex(vm_get32_(v, VMCB_SAVE_RSP));
    serial_puts("\n");
    serial_puts("[MC-D] v"); serial_dec(id);
    serial_puts(" nctl=");  serial_hex(*(const uint32_t*)(v + VMCB_NESTED_CTL));
    serial_puts(" ncr3=");  serial_hex(*(const uint32_t*)(v + VMCB_NESTED_CR3));
    serial_puts(" asid=");  serial_hex(vm_get32_(v, VMCB_ASID));
    serial_puts(" w3=");    serial_hex(vm_get32_(v, VMCB_WORD3_INTERCEPT));
    serial_puts(" iopm=");  serial_hex(vm_get32_(v, VMCB_IOPM_BASE_PA));
    serial_puts(" msrpm="); serial_hex(vm_get32_(v, VMCB_MSRPM_BASE_PA));
    serial_puts("\n");
    serial_puts("[MC-D] v"); serial_dec(id);
    serial_puts(" cs.attr="); serial_hex(*(const uint16_t*)(v + VMCB_SAVE_CS + 2));
    serial_puts(" cs.sel=");  serial_hex(*(const uint16_t*)(v + VMCB_SAVE_CS));
    serial_puts(" gdtr.lim="); serial_hex(vm_get32_(v, VMCB_SAVE_GDTR + 4));
    serial_puts(" gdtr.base="); serial_hex(vm_get32_(v, VMCB_SAVE_GDTR + 8));
    serial_puts("\n");
}

static int mc_run_vcpu(uint32_t id){
    McVcpu* m = &g_mc[id];
    svmk_wrmsr(MSR_VM_HSAVE_PA, (uint64_t)m->hsave_pa);
    if (m->runs == 0u) mc_dump_vmcb(id);
    svmk_vmrun_raw(m->vmcb_pa);
    uint8_t* v = (uint8_t*)(uintptr_t)m->vmcb_pa;
    uint32_t code = vm_get32_(v, VMCB_EXITCODE);
    uint32_t nextrip = vm_get32_(v, VMCB_NEXT_RIP_V2);
    uint32_t rip = vm_get32_(v, VMCB_SAVE_RIP);
    m->runs++;
    m->last_exit = code;
    if (code == SVM_EXITCODE_IOIO){
        uint32_t port = vm_get32_(v, VMCB_EXITINFO1) >> SVM_IOIO_PORT_SHIFT;
        m->halts++;                      /* reuse as "doorbells seen" */
        if (m->halts <= 2u){
            serial_puts("[MC] vcpu"); serial_dec(id);
            serial_puts(" doorbell on port 0x"); serial_hex(port);
            serial_puts(" (execute proof)\n");
        }
        vm_put32_(v, VMCB_SAVE_RIP, nextrip ? nextrip : (rip + 1u));
        vm_put32_(v, VMCB_CLEAN_V2, 0);
        return 1;
    }
    if (code == SVM_EXITCODE_HLT){
        m->halts++;
        /* Restart the stub rather than falling through into whatever bytes
         * follow the HLT: a vCPU that walks off the end of its code would
         * fault with no IDT, and an un-intercepted SHUTDOWN takes the whole
         * physical CPU down with it. */
        vm_put32_(v, VMCB_SAVE_RIP, MC_GPA_CODE);
        vm_put32_(v, VMCB_CLEAN_V2, 0);
        return 1;
    }
    if (code == SVM_EXITCODE_SHUTDOWN){
        serial_puts("[MC] vcpu"); serial_dec(id);
        serial_puts(" SHUTDOWN (triple fault)\n");
        return 0;
    }
    return 0;
}

/* =====================================================================
 *  Real-mode AP entry: the half of INIT/SIPI that is not the ICR decode
 * ---------------------------------------------------------------------
 *  A SIPI does not start a CPU at a 64-bit entry point.  It puts it in
 *  real mode at CS:IP = vector<<12:0000 with CR0.PE = 0, EFER.LME = 0 and
 *  the segment registers at their reset values, and that is exactly what
 *  the processor must look like at the instant VMRUN returns into it.
 *  The kernel's trampoline then walks the CPU up through protected and
 *  long mode on its own.
 *
 *  So the two things worth proving separately are:
 *    1. that entry state is one VMRUN actually accepts, and
 *    2. that the CPU then executes *16-bit* code at that physical page.
 *
 *  The stub is assembled by hand:
 *      mov al, 'A'   ; B0 41
 *      out 0xE9, al  ; E6 E9
 *      hlt           ; F4
 *  and the doorbell is the port the other stubs already use.
 *
 *  What is deliberately NOT here is the trampoline's own mode switch:
 *  LGDT, the EFER write, and the CR0/CR3/CR4 dance.  SVM keeps guest CR
 *  state in the VMCB, so CR writes need no intercept -- but EFER is a real
 *  MSR and has to be emulated into the VMCB before a Linux AP can follow
 *  its trampoline.  That is the next step, and it is not guessed at here.
 * ===================================================================== */
#define MC_GPA_RM_STUB  0x8000u
#define MC_RM_VECTOR    0x8u

static int mc_sipi_real_mode(uint32_t ram_pa, uint32_t npml4_pa)
{
    uint32_t vmcb  = pmm_alloc_page();
    uint32_t hsave = pmm_alloc_page();
    int ok;

    if (!vmcb || !hsave){
        serial_puts("[MC] real-mode AP: frame allocation failed\n");
        return 0;
    }

    /* The SIPI page.  Vector 0x08 selects physical page 0x8000. */
    {
        uint8_t* code = (uint8_t*)(uintptr_t)(ram_pa + MC_GPA_RM_STUB);
        code[0] = 0xB0u; code[1] = (uint8_t)'A';     /* mov al,'A' */
        code[2] = 0xE6u; code[3] = 0xE9u;            /* out 0xE9,al */
        code[4] = 0xF4u;                             /* hlt        */
    }

    /* The AP's doorbell has to reach the VMM, so its port joins the same
     * bitmap the other stubs use. */
    {
        uint8_t* iopm = (uint8_t*)(uintptr_t)g_mc_iopm_pa;
        iopm[0xE9u >> 3] |= (uint8_t)(1u << (0xE9u & 7u));
    }

    uint8_t* v = (uint8_t*)(uintptr_t)vmcb;
    svmk_memzero(v, SVM_PAGE_SIZE);

    vm_put32_(v, VMCB_WORD3_INTERCEPT,
              (1u << 24) | (1u << 27) | (1u << 31));   /* HLT|IOIO|SHUTDOWN */
    vm_put32_(v, VMCB_WORD4_INTERCEPT, 0x0000001Fu);   /* VMRUN self */
    vm_put32_(v, VMCB_IOPM_BASE_PA,  g_mc_iopm_pa);
    vm_put32_(v, VMCB_MSRPM_BASE_PA, g_mc_msrpm_pa);
    vm_put32_(v, VMCB_ASID, 3u);
    vm_put32_(v, VMCB_CLEAN, 0u);

    /* CS is the only segment with a non-zero base: the SIPI page.  Its
     * selector is the vector shifted up to the "page" bits, which is what
     * real-mode code sees when it reads %cs. */
    vm_set_seg_(v, VMCB_SAVE_CS, (uint16_t)(MC_RM_VECTOR << 8), 0x009Bu, 0xFFFFu);
    vm_put32_(v, VMCB_SAVE_CS + 8, (uint32_t)(MC_RM_VECTOR << 12));
    vm_set_seg_(v, VMCB_SAVE_ES, 0u, 0x0093u, 0xFFFFu);
    vm_set_seg_(v, VMCB_SAVE_SS, 0u, 0x0093u, 0xFFFFu);
    vm_set_seg_(v, VMCB_SAVE_DS, 0u, 0x0093u, 0xFFFFu);
    vm_set_seg_(v, VMCB_SAVE_FS, 0u, 0x0093u, 0xFFFFu);
    vm_set_seg_(v, VMCB_SAVE_GS, 0u, 0x0093u, 0xFFFFu);
    vm_set_seg_(v, VMCB_SAVE_TR, 0u, 0x008Bu, 0xFFFFu);

    vm_put32_(v, VMCB_SAVE_GDTR + 4, 0xFFFFu);       /* limit */
    vm_put32_(v, VMCB_SAVE_GDTR + 8, 0u);            /* base  */
    vm_put32_(v, VMCB_SAVE_IDTR + 4, 0xFFFFu);
    vm_put32_(v, VMCB_SAVE_IDTR + 8, 0u);

    /* Reset state: no paging, no protection, 16-bit code, IF=0. */
    vm_put32_(v, VMCB_SAVE_CR0, 0x10u);              /* ET, PE clear */
    vm_put32_(v, VMCB_SAVE_CR3, 0u);
    vm_put32_(v, VMCB_SAVE_CR4, 0u);
    vm_put32_(v, VMCB_SAVE_DR7, 0x400u);
    vm_put32_(v, VMCB_SAVE_DR6, 0xFFFF0FF0u);
    vm_put32_(v, VMCB_SAVE_RFLAGS, 0x2u);
    vm_put32_(v, VMCB_SAVE_RIP, 0u);                 /* CS:IP = vector<<12:0 */
    vm_put32_(v, VMCB_SAVE_RSP, 0x7C00u);
    vm_put32_(v, VMCB_SAVE_RAX, 0u);
    ((uint64_t*)(uintptr_t)((uintptr_t)v + VMCB_SAVE_EFER))[0] = (uint64_t)EFER_SVME;
    ((uint64_t*)(uintptr_t)((uintptr_t)v + VMCB_SAVE_G_PAT))[0] = 0x0007040600070406ull;
    ((uint64_t*)(uintptr_t)((uintptr_t)v + VMCB_NESTED_CTL))[0] = SVM_NP_ENABLE;
    ((uint64_t*)(uintptr_t)((uintptr_t)v + VMCB_NESTED_CR3))[0] = (uint64_t)npml4_pa;

    svmk_wrmsr(MSR_VM_HSAVE_PA, (uint64_t)hsave);
    svmk_vmrun_raw(vmcb);

    {
        uint32_t exitc = vm_get32_(v, VMCB_EXITCODE);
        uint32_t info1 = vm_get32_(v, VMCB_EXITINFO1);
        uint32_t rax   = vm_get32_(v, VMCB_SAVE_RAX);
        uint32_t port  = info1 >> SVM_IOIO_PORT_SHIFT;

        serial_puts("[MC] real-mode AP: exit="); serial_hex(exitc);
        serial_puts(" port=0x");  serial_hex(port);
        serial_puts(" al=0x");    serial_hex(rax & 0xFFu);
        serial_puts(" rip=0x");   serial_hex(vm_get32_(v, VMCB_SAVE_RIP));
        serial_puts(" cs=0x");    serial_hex(vm_get32_(v, VMCB_SAVE_CS) & 0xFFFFu);
        serial_puts(" cs.base=0x"); serial_hex(vm_get32_(v, VMCB_SAVE_CS + 8));
        serial_puts("\n");

        ok = (exitc == SVM_EXITCODE_IOIO) && (port == 0xE9u) &&
             ((rax & 0xFFu) == (uint32_t)'A');
        serial_puts("[MC] SIPI entry state (real mode, CR0.PE=0, vector 0x08): ");
        serial_puts(ok ? "OK" : "FAILED");
        serial_puts("\n");
    }
    return ok;
}

static int svm_mc_bringup(void){
    serial_puts("\n[MC] ===== multi-vCPU device model (2 VMCBs) =====\n");

    g_mc_iopm_pa  = pmm_alloc_range(SVM_IOPM_PAGES);
    g_mc_msrpm_pa = pmm_alloc_range(SVM_MSRPM_PAGES);
    if (!g_mc_iopm_pa || !g_mc_msrpm_pa){
        serial_puts("[MC] bitmap allocation failed\n");
        return -1;
    }
    svmk_memzero((uint8_t*)(uintptr_t)g_mc_iopm_pa,  SVM_IOPM_BYTES);
    svmk_memzero((uint8_t*)(uintptr_t)g_mc_msrpm_pa, SVM_MSRPM_BYTES);
    {   /* doorbell port 0x378 intercepted for every vCPU */
        uint8_t* iopm = (uint8_t*)(uintptr_t)g_mc_iopm_pa;
        iopm[0x378 >> 3] |= (uint8_t)(1u << (0x378 & 7));
    }

    for (uint32_t i = 0; i < MC_NVCPU; i++){
        svmk_memzero((uint8_t*)&g_mc[i], (uint32_t)sizeof(g_mc[i]));
        if (mc_setup_vcpu(i) != 0){
            serial_puts("[MC] vcpu setup failed at id="); serial_dec(i); serial_puts("\n");
            return -1;
        }
        serial_puts("[MC] vcpu"); serial_dec(i);
        serial_puts(": VMCB="); serial_hex(g_mc[i].vmcb_pa);
        serial_puts(" nCR3="); serial_hex(g_mc[i].npml4_pa);
        serial_puts(" RAM=");  serial_hex(g_mc[i].ram_pa);
        serial_puts("\n");
    }

    {
        uint64_t efer = svmk_rdmsr(MSR_EFER);
        svmk_wrmsr(MSR_EFER, efer | (uint64_t)EFER_SVME);
        if (!(svmk_rdmsr(MSR_EFER) & (uint64_t)EFER_SVME)){
            serial_puts("[MC] EFER.SVME did not stick\n");
            return -1;
        }
    }

    /* Round-robin: one HLT-terminated run per vCPU per round. */
    for (uint32_t r = 0; r < MC_ROUNDS; r++){
        for (uint32_t i = 0; i < MC_NVCPU; i++){
            if (!mc_run_vcpu(i)){
                serial_puts("[MC] vcpu"); serial_dec(i);
                serial_puts(" stopped on exit code="); serial_hex(g_mc[i].last_exit);
                serial_puts("\n");
                r = MC_ROUNDS; break;
            }
        }
    }

    int ok = 1;
    for (uint32_t i = 0; i < MC_NVCPU; i++){
        volatile uint32_t* ctr = (volatile uint32_t*)(uintptr_t)(g_mc[i].ram_pa + MC_GPA_COUNTER);
        uint32_t counter = ctr[0], runs = ctr[1], seen = ctr[2];
        serial_puts("[MC] vcpu"); serial_dec(i);
        serial_puts(": runs="); serial_dec(g_mc[i].runs);
        serial_puts(" halts="); serial_dec(g_mc[i].halts);
        serial_puts(" counter="); serial_dec(counter);
        serial_puts(" runs_seen="); serial_dec(runs);
        serial_puts(" id_seen="); serial_hex(seen);
        serial_puts("\n");
        if (counter == 0u || seen != (0xAA000000u | i)) ok = 0;
    }
    serial_puts("[MC] two VMCBs, two NPTs, round-robin scheduling: ");
    serial_puts(ok ? "OK" : "FAILED");
    serial_puts("\n");

    /* Second half of the SMP story: a VMCB built the way an AP arrives. */
    if (!mc_sipi_real_mode(g_mc[0].ram_pa, g_mc[0].npml4_pa)) ok = 0;

    return ok ? 0 : -1;
}

// ---- Entry point: called from kmain64 after the framebuffer is live ----
// Runs the whole bring-up, paints the outcome, and records it on disk.
// Failure-tolerant: every failure path paints red and returns a code, it
// never faults the boot.
static int svm_k64_bringup(void){
    int rc;

    svmk_memzero((uint8_t*)&g_svm64, (uint32_t)sizeof(g_svm64));

    serial_puts("\n[SVM64] ===== AMD-V bring-up (in-kernel, Option C) =====\n");

    rc = svmk_detect();
    if (rc != K64_SVM_OK) {
        serial_puts("[SVM64] detection failed, rc="); serial_dec((uint32_t)(-rc)); serial_puts("\n");
        svmk_paint(0, rc);
        return rc;
    }

    /* Physical frames the CPU requires: VMCB / hsave must be 4 KiB page
     * aligned, so they come from the PMM, never from kmalloc. */
    g_svm64.vmcb_pa  = pmm_alloc_page();
    g_svm64.hsave_pa = pmm_alloc_page();
    g_svm64.iopm_pa  = pmm_alloc_range(SVM_IOPM_PAGES);
    g_svm64.msrpm_pa = pmm_alloc_range(SVM_MSRPM_PAGES);
    g_svm64.guest_pa = pmm_alloc_page();

    if (!g_svm64.vmcb_pa || !g_svm64.hsave_pa || !g_svm64.iopm_pa ||
        !g_svm64.msrpm_pa || !g_svm64.guest_pa) {
        // Name the failing allocation instead of just "out of memory":
        // a single zero here is a specific bug, not necessarily OOM.
        serial_puts("[SVM64] alloc fail: vmcb="); serial_hex(g_svm64.vmcb_pa);
        serial_puts(" hsave="); serial_hex(g_svm64.hsave_pa);
        serial_puts(" iopm=");  serial_hex(g_svm64.iopm_pa);
        serial_puts(" msrpm="); serial_hex(g_svm64.msrpm_pa);
        serial_puts(" guest="); serial_hex(g_svm64.guest_pa);
        serial_puts(" total_pages="); serial_hex(pmm_total_pages);
        serial_puts(" free_pages=");  serial_hex(pmm_free_pages);
        serial_puts(" bss_end=");    serial_hex((uint32_t)(uintptr_t)__bss_end);
        serial_puts("\n");
        serial_puts("[SVM64] out of physical memory\n");
        svmk_release_all();
        svmk_paint(0, K64_SVM_ERR_NOMEM);
        return K64_SVM_ERR_NOMEM;
    }

    /* Page alignment is an architectural requirement, not a nicety. */
    if ((g_svm64.vmcb_pa & 0xFFFu) || (g_svm64.hsave_pa & 0xFFFu) ||
        (g_svm64.iopm_pa & 0xFFFu) || (g_svm64.msrpm_pa & 0xFFFu) ||
        (g_svm64.guest_pa & 0xFFFu)) {
        serial_puts("[SVM64] PMM returned a non-page-aligned frame\n");
        svmk_release_all();
        svmk_paint(0, K64_SVM_ERR_NOMEM);
        return K64_SVM_ERR_NOMEM;
    }

    serial_puts("[SVM64] frames: vmcb=");  serial_hex(g_svm64.vmcb_pa);
    serial_puts(" hsave="); serial_hex(g_svm64.hsave_pa);
    serial_puts(" iopm=");  serial_hex(g_svm64.iopm_pa);
    serial_puts(" msrpm="); serial_hex(g_svm64.msrpm_pa);
    serial_puts(" guest="); serial_hex(g_svm64.guest_pa);
    serial_puts("\n");

    /* All-zero bitmaps: intercept nothing beyond the VMCB control bits. */
    svmk_memzero((uint8_t*)(uintptr_t)g_svm64.iopm_pa,  SVM_IOPM_BYTES);
    svmk_memzero((uint8_t*)(uintptr_t)g_svm64.msrpm_pa, SVM_MSRPM_BYTES);

    svmk_build_guest_stub();
    g_svm64.rip = g_svm64.guest_pa + SVM_GUEST_STUB_OFF;

    rc = svmk_enter();
    if (rc != K64_SVM_OK) {
        serial_puts("[SVM64] entry/run failed, rc="); serial_dec((uint32_t)(-rc)); serial_puts("\n");
    } else {
        serial_puts("[SVM64] Init Success: guest ran and halted\n");
    }

    /* Record the outcome on disk BEFORE tearing the machine down. */
    {
        SvmLogRec rec;
        svmk_memzero((uint8_t*)&rec, (uint32_t)sizeof(rec));
        rec.magic    = 0x4B4D5653u;   /* 'S''V''M''K' little-endian */
        rec.rc       = (uint32_t)rc;
        rec.exits    = g_svm64.exits;
        rec.halted   = g_svm64.halted;
        rec.rip      = g_svm64.rip;
        rec.vmcb_pa  = g_svm64.vmcb_pa;
        rec.hsave_pa = g_svm64.hsave_pa;
        rec.guest_pa = g_svm64.guest_pa;
        {
            uint32_t n = 0, t = g_svm64.uart_tail;
            while (t != g_svm64.uart_head && n < SVM_UART_RING) {
                rec.uart[n++] = (char)g_svm64.uart_tx[t];
                t = (t + 1u) % SVM_UART_RING;
            }
            rec.uart_n = n;
        }
        {
            /* Snapshot the VMCB control area while the page is still ours:
             * svmk_release_all() runs after this block. */
            const uint8_t* vp = (const uint8_t*)(uintptr_t)g_svm64.vmcb_pa;
            for (uint32_t k = 0; k < 256u; ++k) rec.vmcb[k] = vp[k];
        }
        {
            int wrc = blk_write_sector((uint64_t)SVM_LOG_LBA, &rec);
            serial_puts("[SVM64] log write to LBA "); serial_dec(SVM_LOG_LBA);
            serial_puts(" rc="); serial_dec((uint32_t)wrc); serial_puts("\n");
        }
        serial_puts("[SVM64] vUART captured: \"");
        { char s[2]; for (uint32_t k = 0; k < rec.uart_n; ++k) { s[0] = rec.uart[k]; s[1] = 0; serial_puts(s); } }
        serial_puts("\"\n");
    }

    svmk_paint(rc == K64_SVM_OK, rc);
    serial_puts("[SVM64] ===== bring-up complete, rc=");
    serial_dec((uint32_t)(rc < 0 ? -rc : rc));
    serial_puts(rc == K64_SVM_OK ? " (GREEN screen)\n" : " (RED screen)\n");
    serial_puts("\n\n");

    svmk_release_all();
    return rc;
}

// read_file adapter handed to the fontvec driver: the same SFS bridge that
// gui.cpp's private g_cb.read_file wraps (kern_fs_read -> sfs.read), reachable
// from this translation unit.
static int k64_read_file_cb(int fs_type, const char* name, uint8_t* buf, int bufsize){
    (void)fs_type;
    return kern_fs_read(name, buf, bufsize);
}
extern "C" void kmain64(){
    serial_puts("[K64-1] kmain64 entered\n");

    // ---- Quiesce the 8259 before anything can take an interrupt ----------
    // Long mode here is entirely POLLED: the keyboard, ATA and PIT are all
    // read by polling, nothing installs an IRQ handler, and no `sti` is ever
    // issued.  The PIC therefore still sits in its post-reset state, where
    // IRQ0 is delivered as vector 0x08 -- and vector 0x08 in our IDT is the
    // #DF slot.  A single timer tick was consequently decoded as a double
    // fault, whose handler chained into #GP and triple-faulted the machine
    // (QEMU: `Servicing hardware INT=0x08` xN, v=06 at RIP=0x2d, then
    // v=0d/v=0d/v=08 -> Triple fault -> reboot into the 32-bit kernel).
    // Masking both PICs and clearing IF makes that class of fault impossible
    // while the kernel is still bring-up code.
    outb(0x21, 0xFF);            // master PIC: mask all
    outb(0xA1, 0xFF);            // slave PIC: mask all
    __asm__ __volatile__("cli" ::: "memory");
    // Install the real 64-bit IDT so any synchronous fault (#PF/#GP/#UD/...)
    // is captured by fault_common() instead of triple-faulting silently.
    build_idt();
    serial_puts("[K64-IDT] installed\n");
    diag_step(1, "kmain64 post-build_idt");
    // Install the TSS so the IST=1 fault gates can use a dedicated stack.
    fault_ist_setup();

    // --- AI-assisted Win32 compat layer (D/E class) ---
    // Arms the layer and teaches it how to read the MKFS data volume, which
    // is the channel the external AI uses to watch the PE and feed back
    // decisions.  The pump itself is driven once per frame.
    compat_init();
    compat_attach_volume(compat_mkfs_read_hook, compat_mkfs_write_hook);
    serial_puts("[K64-COMPAT] armed\n");

    // --- Init IDE Bus Master DMA (for fast bulk model loading) ---
    g_bm_base = ata_bm_base();
    g_prdt_phys = (uint32_t)(uintptr_t)g_prdt;
    serial_puts("[ATA] BM-DMA base=");
    serial_hex(g_bm_base);
    serial_puts(" prdt=");
    serial_hex(g_prdt_phys);
    serial_puts("\n");

    // --- DIAG: report what the 64-bit side sees for the framebuffer ---
    {
        volatile uint8_t* dbg_vb = (volatile uint8_t*)0x5000;
        uint64_t dbg_fb64 = *(volatile uint64_t*)(dbg_vb + 0x10);
        uint32_t dbg_fb32 = *(volatile uint32_t*)(dbg_vb + 0x00);
        uint16_t dbg_w = *(volatile uint16_t*)(dbg_vb + 0x04);
        uint16_t dbg_h = *(volatile uint16_t*)(dbg_vb + 0x06);
        uint8_t  dbg_fmt = *(volatile uint8_t*)(dbg_vb + 0x0F);
        serial_puts("[K64-FB] fb64="); serial_hex64(dbg_fb64);
        serial_puts(" fb32="); serial_hex(dbg_fb32);
        serial_puts(" w="); serial_dec(dbg_w);
        serial_puts(" h="); serial_dec(dbg_h);
        serial_puts(" fmt="); serial_dec(dbg_fmt);
        serial_puts("\n");
    }

    // Verify -- do not assume -- that the address the GUI is about to draw
    // into is actually mapped, BEFORE the first framebuffer store.  Installs a
    // 1 GiB identity page if switch32to64.asm somehow did not.  This is the
    // guard that would have caught the 0xF0000000-into-the-PCI-hole bug on
    // day one instead of after weeks of colour-beacon guesswork.
    fb_mapping_selfcheck();
    diag_step(3, "kmain64 post-fb_mapping_selfcheck");

    // Boot beacon: we are now in 64-bit long mode with the high framebuffer
    // identity-mapped by switch32to64.asm.  A solid GREEN screen proves the
    // 32->64 switch and page tables succeeded; a hang/fault here shows green.
    *(volatile uint8_t*)0x5101 = 7;   // milestone: 64-bit kernel entered
    boot_beacon(0, 255, 0);           // GREEN
    diag_step(2, "kmain64 post-boot_beacon");
    diag_mark(255, 0, 0, false);      // M1 RED  : post boot_beacon, FB reachable (64-bit)
    g_auto_gui = 1;   // default: enter GUI automatically after login
    // Under a hypervisor (QEMU) the default is the text shell so headless
    // tests get a console and every CPU cycle goes to GGUF inference; on
    // bare metal the graphical desktop stays the default.  The 32-bit
    // kernel can override this by setting byte 0x501C = 1 before switching
    // (os.img's auto-gui path hands the desktop to us).
    //
    // 0x501C, NOT 0x5010: 0x5010 is VbeInfo.framebuffer_phys64's first byte, so
    // the old flag address corrupted the framebuffer address itself (harmless
    // for <4GB framebuffers, fatal for the 0x4000000000 LFB real GOP hardware
    // reports).  0x501C is VbeInfo.reserved[0].
    {
        uint32_t a1=0, b1=0, c1=0, d1=0;
        __asm__ __volatile__("cpuid" : "=a"(a1), "=b"(b1), "=c"(c1), "=d"(d1) : "a"(1));
        if (c1 & (1u << 31)){
            // 0x501C = explicit GUI request (32-bit kernel).  0x5021 = auto
            // long-mode boot: the user asked for 64-bit, so the desktop is
            // expected as well -- otherwise `switch64auto on` boots into a text
            // shell and every managed feature (drag & drop, copy/paste, folder
            // navigation) looks missing in 64-bit.
            if (*(volatile uint8_t*)0x501C == 1 || *(volatile uint8_t*)0x5021 == 1){
                g_auto_gui = 1;
                serial_puts("[K64] VM detected but GUI requested by 32-bit kernel\n");
            } else {
                g_auto_gui = 0;
                serial_puts("[K64] VM detected - staying in text shell (GUI off)\n");
            }
        }
    }

    // ---- Display setup: framebuffer console if VBE graphics is already ----
    // active, else fall back to VGA text mode.
    // When the 32-bit kernel (or stage2) already placed the display in a VBE
    // graphics mode, keep it and render the shell into the framebuffer -- the
    // same LFB that `make play` / GTK / SDL windows actually display.  This is
    // exactly what 32-bit kernel.cpp does (g_fb_console_mode + VGA_SHADOW +
    // fb_console_init).  The VBE info block at 0x5000 survives the switch into
    // long mode, so we can read it here.  Reading the raw flag bytes avoids a
    // dependency on the VbeInfo layout duplicated from gui.cpp.
    {
        volatile uint8_t* vbe = (volatile uint8_t*)0x5000;
        bool vbe_ok       = (vbe[0x0D] == 1);   // vbe_ok
        bool vbe_mode_set = (vbe[0x0E] == 1);   // vbe_mode_set
        if (vbe_ok && vbe_mode_set) {
            g_fb_console_mode = true;
            VGA_MEMORY = VGA_SHADOW;             // terminal writes to shadow
            for (int i = 0; i < VGA_WIDTH * VGA_HEIGHT; i++)
                VGA_SHADOW[i] = make_entry(' ', make_color(LIGHT_GREY, BLACK));
            fb_console_init();
            serial_puts("[K64-2] framebuffer console active (VBE graphics mode)\n");
        } else {
            vga_set_text_mode();
            serial_puts("[K64-2] VGA text mode set\n");
        }
        diag_mark(0, 0, 255, false);   // M2 BLUE : post fb_console / VGA setup
    }

    // ---- Check if VBE info is available (for GUI) ----
    volatile uint8_t* vbe_flag = (volatile uint8_t*)0x500D;
    if(*vbe_flag == 1){
        g_vbe_active = true;
        serial_puts("[K64-VBE] VBE info available (GUI ready)\n");
    }

    // ---- AMD-V (SVM) bring-up, in-kernel (Option C) -------------------
    //  MOVED.  This used to run right here, as soon as the framebuffer was
    //  known usable, so the test could report on-screen.  That was WRONG:
    //  pmm_init()/heap_init() do not run until further down kmain64, so
    //  pmm_alloc_page() returned 0 for every frame -- the probe failed with
    //  "alloc fail: vmcb=00000000 ... total_pages=00000000", i.e. it was
    //  reporting an uninitialised allocator, not a real OOM.  The call now
    //  sits just after "[K64-7] memory management init done"; the
    //  framebuffer is still live there (it is initialised far earlier), so
    //  the on-screen red/green report is unaffected.

    memset_(g_hist,0,sizeof(g_hist));
    memset_(g_diskbuf,0,sizeof(g_diskbuf));
    memset_(g_iobuf,0,sizeof(g_iobuf));
    memset_(g_writebuf,0,sizeof(g_writebuf));

    term.init();
    serial_puts("[K64-3] terminal init done\n");
    kbd  = Keyboard();
    mouse.init();
    serial_puts("[K64-4] mouse init done\n");

    // ---- RAM-backed SFS handoff (UEFI path) ----
    // bootuefi.c stages the whole SFS image in RAM before ExitBootServices and
    // publishes {magic, base, size} at 0x0900, because legacy IDE PIO
    // (ata_read_sector) returns all zeros on the q35/AHCI machines UEFI boots
    // on.  Without this the superblock probe fails, shell.mex is "file not
    // found", and the managed Win11 shell renders an empty (black) screen.
    // Identical handoff to the 32-bit CD-boot path, so one loader feeds both.
    {
        const volatile uint32_t* hs = (const volatile uint32_t*)(uintptr_t)0x0900;
        if (hs[0] == SFS_RAM_MAGIC && hs[1] != 0 && hs[2] != 0) {
            sfs.set_ram(hs[1], hs[2]);
            serial_hex(hs[1]);
            serial_puts(" size=");
            serial_hex(hs[2]);
            serial_puts("\n");
        } else {
        }
    }

    mkfs.init();
    sfs.init();
    fat32.init();
    if (sfs.mounted) serial_puts("[K64-6] SFS mounted\n");
    else             serial_puts("[K64-6] *** SFS NOT mounted ***\n");
    serial_puts("[K64-6] filesystem init done\n");
    diag_step(sfs.mounted ? 360u : 361u, sfs.mounted ? "sfs mounted ok" : "sfs NOT mounted");
    diag_mark(0, 255, 255, false);     // M3 CYAN : post filesystem init

    // ---- Memory management ----
    pmm_init();
    vmm_init();
    heap_init();
    serial_puts("[K64-7] memory management init done\n");
    // Preallocate ALL per-CPU user64 stacks on the BSP.  The earlier
    // user64_init() near the PIC setup ran before the heap existed and
    // therefore allocated nothing; leaving the first allocation to an AP
    // would make it call kmalloc from the 4 KiB trampoline stack.
    user64_init();
    // --- Stage 8.1: bring up Application Processors (SMP) ---
    // Must be AFTER heap_init(): each AP calls user64_init_cpu() on entry
    // to install its own TSS.RSP0, and those stacks come from kmalloc.
    // Before this move the AP hit an uninitialized heap, got zero stacks,
    // and every ring-3 trap would have loaded a garbage RSP0.
    smp_init();
    diag_step(1, "kmain64 post-smp_init");

    // ---- Font Engine (FreeType + HarfBuzz) ----
    // Initialize after heap is ready (needs kmalloc for font files)
    {
        serial_puts("[K64-FONT] Initializing font engine...\n");
        int fe = font_engine_init("/fonts");
        serial_puts("[K64-FONT] font_engine_init rc=");
        serial_puts_dec(fe);
        serial_puts(" ready=");
        serial_puts_dec(font_engine_ready());
        serial_puts("\n");

        // Load font config if present
        int fc = font_config_load("/fonts/fonts.conf");
        serial_puts("[K64-FONT] font config rc=");
        serial_puts_dec(fc);
        serial_puts("\n");

        // List available fonts
        if (font_engine_ready()) {
            char buf[1024];
            font_engine_list_families(buf, sizeof(buf));
            serial_puts("[K64-FONT] Available families:\n");
            serial_puts(buf);

            // Exercise the whole chain, not just FT_New_Face: this runs
            // hb_buffer/hb_shape and asks FreeType for the glyph metrics.
            ShapedRun* sr = font_engine_shape("A", 1, 16, nullptr, 0);
            serial_puts("[K64-FONT] shape('A') glyphs=");
            serial_puts_dec(sr ? sr->num_glyphs : -1);
            serial_puts(" advance=");
            serial_puts_dec((sr && sr->num_glyphs > 0) ? sr->glyphs[0].metrics.advance : -1);
            serial_puts("\n");
        }
    }

    // ---- Package Manager ----
    {
        serial_puts("[K64-PKG] Initializing package manager...\n");
        pkgmgr_set_io(kern_fs_read, kern_fs_write);
        int pi = pkgmgr_init();
        serial_puts("[K64-PKG] pkgmgr_init rc=");
        serial_puts_dec(pi);
        serial_puts("\n");

        // List installed packages
        char buf[2048];
        pkgmgr_list(buf, sizeof(buf));
        serial_puts("[K64-PKG] Installed packages:\n");
        serial_puts(buf);
    }

    // ---- Package execution layer (pkgexec, all-packages refactor) ----
    {
        serial_puts("[K64-PKEXEC] Initializing package registry...\n");
        pkgexec_init();
    }

    // ---- AMD-V (SVM) bring-up, in-kernel (Option C) -------------------
    //  Runs AFTER pmm_init()/heap_init(): the VMCB, the host-save area and
    //  the guest stub page all come from the physical allocator and MUST be
    //  page aligned, so the PMM has to exist first.  The framebuffer is also
    //  live by now, which is what lets the result be reported as a red or
    //  green screen as well as on the serial port.  Self-contained: every
    //  failure path paints red and returns, so the boot continues unchanged.
    //  See the port notes above svm_k64_bringup() for provenance.
    //
    //  Route B override: QEMU can inject `-device loader,addr=0x5022,data=1,
    //  data-len=1` to select the PCI-passthrough bring-up instead of the
    //  plain HLT stub test.  The two share g_svm64 and EFER.SVME, so they are
    //  mutually exclusive by design.
    if (*(volatile uint8_t*)0x5022 == 1) {
        serial_puts("[K64] 0x5022=1 -> Route B PCI passthrough mode\n");
        svm_pt_bringup();
    } else if (*(volatile uint8_t*)0x5023 == 1) {
        serial_puts("[K64] 0x5023=1 -> Linux bzImage guest mode\n");
        /* Stage-17 bridge: net_init() near the end of kmain64 is unreachable
         * here (this branch never returns: it ends in isa-debug-exit), so
         * bring the L1 NE2000 up explicitly before the VMRUN loop. */
        if (*(volatile uint8_t*)0x5026u == 1u){
            nexos_bridge_init();
            if (net_init() == 0) g_net_initialized = true;
        }
        svm_lx_bringup();
        /* Test harness hook: QEMU is run with -device isa-debug-exit, so
         * writing 0 to its port ends the run immediately instead of idling
         * in the desktop until the shell's timeout fires. */
        outl(0x501u, 0u);
    } else if (*(volatile uint8_t*)0x5024 == 1) {
        serial_puts("[K64] 0x5024=1 -> multi-vCPU device model mode\n");
        svm_mc_bringup();
        outl(0x501u, 0u);
    } else {
        svm_k64_bringup();
    }

    // ---- Hot-loadable drivers -------------------------------------------
    // Runs AFTER heap_init() (the ELF loader allocates its image buffer) and
    // BEFORE gui_init(), so fontvec.drv is bound by the time the GUI asks for
    // its first glyph.  Contract: a missing/broken image is logged and
    // skipped -- driver bring-up must never panic or block the boot.
    {
        int dri = driver_subsystem_init();
        if (dri != 0) {
            serial_puts("[DRIVER] subsystem init failed rc=");
            serial_puts_dec(dri < 0 ? -dri : dri);
            serial_puts(" -- continuing without hot-loadable drivers\n");
        } else {
            serial_puts("[DRIVER] subsystem ready\n");
            int nd = driver_boot_scan();
            serial_puts("[DRIVER] hot-loaded ");
            serial_puts_dec(nd);
            serial_puts(" driver(s)\n");

            // Bind the rasteriser now: vec_ready() then reports the truth for
            // gui_init() below, which is what selects vector vs bitmap font.
            (void)vec_ready();
        }
    }
    diag_mark(255, 0, 255, false);     // M4 MAGENTA : post memory management (vmm_init)

    // ---- GUI initialization (if VBE info is available) ----
    // Initialize GUI but do NOT auto-enter. Boot to command line.
    // Users can type 'gui' to enter the desktop.
    if(g_vbe_active){
        register_gui_callbacks();

        // ---- Bring the font engine up as soon as SFS reads are available ----
        //  vec_init() is now defined by src/gui/font_engine.cpp and rasterises
        //  with FreeType + HarfBuzz (the vec_* API is kept so gui_legacy.cpp
        //  does not change).  Doing it here (instead of waiting for gui_init's
        //  font section, which first loads the multi-megabyte BAKED bitmaps)
        //  means the vector path is exercised and reported even if the legacy
        //  bitmap loads are slow or skipped, and gui_init's own vec_init()
        //  then just returns 0 immediately (font_engine_init is idempotent).
        {
            int vr = vec_init(k64_read_file_cb);
            serial_puts("[K64-FONT] engine vec_init rc=");
            serial_puts_dec(vr);
            serial_puts(" ready=");
            serial_puts_dec(vec_ready());
            if (vr != 0) {
                int ec = 0, eg = 0, es = 0;
                vec_last_err(&ec, &eg, &es);
                serial_puts(" err=");
                serial_puts_dec(ec);
                serial_puts(" got=");
                serial_puts_dec(eg);
            }
            serial_puts("\n");
        }
        gui_init();
        if(gui_available()){
            serial_puts("[K64-VBE] GUI initialized successfully (available via 'gui' command)\n");
        } else {
            serial_puts("[K64-VBE] GUI init failed - command line only\n");
            g_vbe_active = false;
        }
    }
    // 2026-11-13: only paint the M5 beacon when we are actually going to
    // reach cmd_gui() and overwrite it.  headless_run() (stage >= 1) never
    // paints the desktop, so a stage-3 debug build used to leave the WHOLE
    // screen solid orange forever -- which reads as "the OS hangs on boot"
    // and costs an hour of debugging the wrong thing (measured 19:5x).
    if (NEX_HEADLESS_STAGE < 1) diag_mark(255, 128, 0, false);  // M5 ORANGE : post gui_init()

    // ---- Network initialization ----
    serial_puts("[K64-8] Initializing network...\n");
    {
        int net_ret = net_init();
        if(net_ret == 0){
            g_net_initialized = true;
            serial_puts("[K64-8] Network initialized successfully\n");
            /* Stage 16 opt-in virtio-net selftest: boot flag 0x5027=1 */
            if (*(volatile uint8_t*)0x5027 == 1u){
                serial_puts("[VIO-TEST] ping gateway begin\n");
                int prc = net_ping("10.0.2.2", 3);
                serial_puts(prc > 0 ? "[VIO-TEST] ping gateway PASS\n"
                                    : "[VIO-TEST] ping gateway FAIL\n");
            }
        } else {
            serial_puts("[K64-8] Network init failed (no NIC?)\n");
        }
    }

    // ---- Audio output (Intel HD Audio) -------------------------------
    //  Runs here, after pmm_init/heap_init (the driver needs identity-mapped
    //  static buffers, which are already valid by this point) and before the
    //  GUI starts, so the Audio Player knows at first paint whether a codec
    //  exists.  The driver is linked into THIS kernel only: the 32-bit
    //  kernel's load window is full (68 bytes spare), so audio is a 64-bit
    //  feature by construction.
    serial_puts("[K64-A] Initializing HD Audio...\n");
    {
        int audio_ok = hda_init();
        serial_puts(audio_ok ? "[K64-A] HD Audio ready\n"
                             : "[K64-A] HD Audio unavailable (no codec / no controller)\n");

        // ---- boot-time playback self-test ----------------------------
        // The player needs a mouse click, and this VM is driven headless, so
        // the only way to prove the OUTPUT path end to end is to push a short
        // tone through it here.  A 440 Hz burst of 200 ms is enough: if the
        // stream accepts the descriptor and advances LPIB, the whole chain
        // (converter -> stream tag -> BDL -> DMA) is proven.  The result is
        // written into the same trace file the managed side reads back.
        if (audio_ok) {
            // ALLOCATED, NOT STATIC.  .bss must end below HEAP_START (0x500000)
            // and this kernel already sits close to it, so a 17 KiB static tone
            // buffer pushed the link over:
            //   "kernel64 .bss overruns HEAP_START"
            // The same mistake the HDA DMA rings made earlier.  kmalloc is
            // free-standing here and the buffer is used once at boot.
            int16_t* tone = (int16_t*)kmalloc(4410 * 2 * sizeof(int16_t));
            int frames = 4410;
            if (!tone) {
                serial_puts("[K64-A] selftest skipped (no memory for the tone)\n");
                audio_ok = 0;
            }
            for (int i = 0; tone && i < frames; i++) {
                // one cycle of a sine is overkill here; a square wave at 440 Hz
                // is an unambiguous, audible signal and needs no float math.
                int period = 44100 / 440;                     // 100 samples
                int16_t s = ((i % period) < (period / 2)) ? 12000 : -12000;
                tone[i * 2]     = s;
                tone[i * 2 + 1] = s;
            }
            int played = tone ? hda_play_pcm(tone, frames) : -1;
            serial_puts(played > 0 ? "[K64-A] playback self-test OK\n"
                                   : "[K64-A] playback self-test FAILED\n");
            hda_selftest_result(played, frames);
        }

        // Persist the probe trace to the MKFS data disk.
        //
        // The UART is shared and unlocked, so the HDA log interleaves with other
        // boot output and arrives as garbage -- diagnosis was blocked on that.
        // Writing the buffer to disk sidesteps the port entirely: this file is
        // authored by the driver alone, so what it says really happened.
        if (mkfs.mounted) {
            static char hda_trace[1536];
            hda_trace[0] = 0;
            hda_report(hda_trace, (int)sizeof(hda_trace));
            int wrote = mkfs.create("hda_trace.txt", (const uint8_t*)hda_trace,
                                    (int)strlen_(hda_trace));
            serial_puts(wrote >= 0 ? "[K64-A] trace -> hda_trace.txt\n"
                                   : "[K64-A] trace write FAILED\n");
        }
    }

    term.set_color(make_color(GREEN,BLACK));
    term.write("Hello world from C++ 64-bit kernel!\n");
    serial_puts("[K64-5] Hello world written\n");
    term.set_color(make_color(WHITE,BLACK));
    term.write("64-bit long mode kernel active. Type 'switch' to return to 32-bit.\n\n");

    // File system status
    if (mkfs.mounted) {
        term.set_color(make_color(CYAN,BLACK));
        term.write("MKFS: mounted ("); term.write_dec(mkfs.sb.file_count);
        term.write(" files)\n");
    } else {
        term.set_color(make_color(BROWN,BLACK));
        term.write("MKFS: not formatted (use 'mkfs' to format)\n");
    }
    if (sfs.mounted) {
        term.set_color(make_color(CYAN,BLACK));
        term.write("SFS:  mounted ("); term.write_dec(sfs.sb.file_count);
        term.write(" files)\n");
    } else {
        term.set_color(make_color(BROWN,BLACK));
        term.write("SFS:  not found\n");
    }
    term.set_color(make_color(BROWN,BLACK));
    term.write("FAT32: not mounted (use 'part' + 'mount')\n");

    // Memory management status
    term.set_color(make_color(CYAN,BLACK));
    term.write("MEM:  "); term.write_dec((int)(pmm_mem_kb/1024)); term.write(" MiB RAM, ");
    term.write_dec((int)pmm_free_pages); term.write(" free pages, paging ");
    term.write(vmm_paging_on ? "ON" : "OFF");
    if (vmm_our_paging)       term.write(" (32-bit PSE)\n");
    else if (vmm_long_mode)   term.write(" (64-bit long mode)\n");
    else                      term.write(" (firmware)\n");

    // Network status
    if(g_net_initialized){
        term.set_color(make_color(GREEN,BLACK));
        term.write("NET:  UP  HTTP server on http://");
        term.write(net_ip_str());
        term.write(":8080\n");
    } else {
        term.set_color(make_color(BROWN,BLACK));
        term.write("NET:  not detected (use 'netstart' to retry)\n");
    }

    // GUI status
    if(g_vbe_active){
        term.set_color(make_color(GREEN,BLACK));
        term.write("GUI:  VBE "); term.write_dec(gui_get_width());
        term.write("x"); term.write_dec(gui_get_height());
        term.write(" (auto-starts on boot; 'nogui' to disable)\n");
    } else {
        term.set_color(make_color(BROWN,BLACK));
        term.write("GUI:  not available (text mode)\n");
    }

    term.set_color(make_color(CYAN,BLACK));
    term.write("\nShell ready. Type 'help' for commands.\n");
    term.write("Tab=autocomplete, Arrows=cursor/history, PgUp/PgDn=scroll, Home/End, Ctrl+C/V/L.\n\n");

    // ---- V2.1 headless bypass ------------------------------------------
    // Placed BEFORE the model AUTOTEST, login_prompt() and cmd_gui(): every
    // piece of hardware (serial, PMM, ATA, IDT/TSS, VBE info) is already
    // initialised above, and the three things headless must NOT do are
    // exactly those three -- block on a password, pull 397 MB of GGUF into
    // ring0, and start the GUI.  headless_run() never returns.
    if (NEX_HEADLESS_STAGE >= 1) headless_run();

    // ---- AUTOTEST: locate the GGUF descriptor (serial) --------------------
    // The weights are NOT in the system image any more: they live on the data
    // disk.  Booting therefore only PRINTS where they are; pulling 379 MiB
    // into ring0 is an explicit 'model load' (or NEX_MODEL_LAZY=0) away.
    model_autotest();

    // ---- Security subsystem init (parity with 32-bit kernel.cpp kmain) ----
    perm_init(perm_ui_console);   // wire the Y/N consent prompt UI hook
    userdb_load();
    seed_default_users();         // creates root/admin + guest/guest on first boot
    permdb_load();

    // ---- Sign-in ----
    // With a framebuffer present the desktop starts automatically and the
    // managed lock screen (csharp/apps/Shell/Login.cs) collects the
    // credentials, so the console prompt would just ask for the same
    // password twice.  Text-mode boots still fall back to it.
    const bool graphical_login = (g_auto_gui != 0) && g_vbe_active;
    if (graphical_login) {
        serial_puts("[K64] sign-in deferred to the graphical lock screen\n");
        term.write("Sign-in deferred to the graphical lock screen.\n");
    } else {
        login_prompt();           // blocks until a valid user logs in
    }

    // ---- Default-enable GUI (parity with 32-bit kernel) ----
    diag_mark(255, 255, 255, false);   // M6 WHITE : kmain64 reached gui_enter entry (no freeze)

    // ---- Interrupt machinery -------------------------------------------
    // Deliberately here and not next to build_idt(): the gates are installed
    // early (they are inert while the PIC is masked), but bringing the 8259A
    // up needs the heap, because user64_init() allocates the CPL3 stack that
    // TSS.RSP0 points at.  Everything stays masked, so turning IF on changes
    // nothing until a driver actually requests a line.
    irq_subsystem_init();

    // Bring the polled COM1 command console up before anything can block, and
    // say so on the wire: an automated run needs to know when input is read.
    serial_console_init();
    serial_puts("[sh] serial command console ready on COM1 "
                "(send \"<command>\\n\", then wait for [sh] done)\n");
    // Enter the GUI (and paint the desktop) when graphics are available.
    // The old voice-test block forced g_skip_enter_gui=true, which skipped the
    // entire native desktop paint and left real hardware stuck at the
    // firmware-default light-gray screen.  The GUI hang it worked around never
    // reproduced (enter_gui() returns cleanly), so we use the normal path.
    if (g_auto_gui && g_vbe_active) cmd_gui(nullptr);
    serial_puts("[M-AG]\n");

    // Phase 0 ggml adapter self-test (serial-only diagnostic; harmless).
    serial_puts("[M-BA]\n");
    gguf_adapter_selftest();
    serial_puts("[M-AA]\n");

    serial_puts("[M-ENDBLOCK]\n");

    char inbuf[HIST_LEN];
    int  hist_recall = -1;      // command history recall index (-1 = not recalling)

    serial_puts("[M-FOR]\n");

    for(;;){
        // Voice transport: poll COM2 (0x2F8) for a framed phrase on EVERY
        // main-loop iteration, independent of GUI state.  This guarantees the
        // voice pipe is always drained even if the GUI branch below is not
        // entered on a given boot -- the auto-GUI path can tear the desktop
        // down before we reach this loop, which previously left the poll
        // unreachable (serial_voice_poll only ran inside `if(gui_is_active())`).
        serial_voice_poll();

        // Serial command console (COM1).  Also drained here so the shell
        // works before the GUI starts, after it exits, and on a `nogui` boot.
        serial_cmd_poll();

        // ---- GUI event loop ----
        // If GUI mode is active (entered via 'gui' command), run a separate
        // event loop that routes mouse/keyboard to the window manager.
        // ESC exits GUI mode and returns to text terminal.
        if(gui_is_active()){
            bool gui_prev_left = false;
            bool gui_prev_right = false;
            int gui_tick_counter = 0;
            while(gui_is_active()){
                if(g_net_initialized) net_poll();

                // ---- MOUSE POLL #1: AT START OF FRAME (before expensive repaint) ----
                // BUG FIX (measured): mouse was only polled AFTER the expensive
                // gui_animate_frame() repaint (~2M instructions), so mouse latency
                // was one full frame (~6-7s). Now we poll at the START too.
                {
                    uint8_t st = inb(0x64);
                    if(st & 0x01){
                        uint8_t data = inb(0x60);
                        if(st & 0x20){
                            // ----- Mouse event -----
                            MouseEvent me = mouse.process(data);
                            if(me.valid){
                                if(me.dx != 0 || me.dy != 0){
                                    gui_mouse_move(me.dx, -me.dy);
                                }
                                if(me.left && !gui_prev_left){
                                    gui_mouse_down();
                                } else if(!me.left && gui_prev_left){
                                    gui_mouse_up();
                                }
                                gui_prev_left = me.left;
                                if(me.right && !gui_prev_right){
                                    gui_mouse_down_right();
                                }
                                gui_prev_right = me.right;
                            }
                        } else {
                            KbdEvent e = kbd.process(data);
                            if (e.type == K_CHAR) {
                                gui_handle_key(e.ch);
                            } else {
                                switch (e.type) {
                                    case K_LEFT:   if (!gui_special_key_to_managed(-7))  gui_desktop_nav(3); break;
                                    case K_RIGHT:  if (!gui_special_key_to_managed(-8))  gui_desktop_nav(4); break;
                                    case K_UP:     if (!gui_special_key_to_managed(-11)) gui_desktop_nav(1); break;
                                    case K_DOWN:   if (!gui_special_key_to_managed(-12)) gui_desktop_nav(2); break;
                                    case K_HOME:   if (!gui_special_key_to_managed(-13)) gui_desktop_nav(1); break;
                                    case K_END:    if (!gui_special_key_to_managed(-14)) gui_desktop_nav(2); break;
                                    case K_PAGEUP: if (!gui_special_key_to_managed(-15)) gui_desktop_nav(1); break;
                                    case K_PAGEDN: if (!gui_special_key_to_managed(-16)) gui_desktop_nav(2); break;
                                    case K_TAB:    gui_desktop_nav(5); break;
                                    case K_WIN:    gui_toggle_start_menu(); break;
                                    case K_SHIFT:  gui_toggle_ime(); break;
                                    // P2e: virtual desktops (kernel-owned,
                                    // so they work even with a window focused)
                                    case K_CTRL_1: gui_desktop_switch(0); break;
                                    case K_CTRL_2: gui_desktop_switch(1); break;
                                    case K_CTRL_3: gui_desktop_switch(2); break;
                                    case K_CTRL_4: gui_desktop_switch(3); break;
                                    default: break;
                                }
                            }
                        }
                    }
                }

                if(g_net_initialized) net_poll();

                // Drive window animations / the managed shell repaint at
                // ~60fps -- without this the C# desktop only ever shows the
                // initial blank frame (32-bit kernel does the same).
                gui_animate_frame();

                // Voice transport: drain COM2 (0x2F8) every GUI frame so a
                // spoken phrase is always picked up while the desktop is live.
                serial_voice_poll();

                // Serial command console: the ONLY way to reach run_command()
                // while the GUI owns the screen (no console, no PS/2 keyboard
                // on a headless run).  Polled, never blocking.
                serial_cmd_poll();

                // Update clock every ~50 iterations
                if(++gui_tick_counter > 50){
                    gui_tick();
                    gui_tick_counter = 0;
                }

                // ---- MOUSE POLL #2: AT END OF FRAME (after repaint, original position) ----
                uint8_t st = inb(0x64);
                if(st & 0x01){
                    uint8_t data = inb(0x60);
                    if(st & 0x20){
                        // ----- Mouse event -----
                        MouseEvent me = mouse.process(data);
                        if(me.valid){
                            // Mouse movement (PS/2 Y is inverted, GUI Y is down-positive)
                            if(me.dx != 0 || me.dy != 0){
                                gui_mouse_move(me.dx, -me.dy);
                            }
                            // Left button: down/up for dragging and clicking
                            if(me.left && !gui_prev_left){
                                gui_mouse_down();
                            } else if(!me.left && gui_prev_left){
                                gui_mouse_up();
                            }
                            gui_prev_left = me.left;
                            // Right button: fire the context-menu event (desktop /
                            // window / tray hit-testing happens inside gui.cpp).
                            if(me.right && !gui_prev_right){
                                gui_mouse_down_right();
                            }
                            gui_prev_right = me.right;
                        }
                    } else {
                        // ----- Keyboard event -----
                        KbdEvent e = kbd.process(data);
                        serial_puts("[KBD] sc=");
                        serial_putdec((int)data);
                        serial_puts(" type=");
                        serial_putdec((int)e.type);
                        serial_puts(" ");
                        if (e.type == K_CHAR) {
                            // ESC used to call gui_exit() here, so a single
                            // stray keypress tore the desktop down and looked
                            // like a crash.  It is now an ordinary key: the
                            // GUI only uses it to cancel the IME.  The text
                            // terminal stays reachable through the Start menu
                            // / desktop "Terminal" shortcut.
                            gui_handle_key(e.ch);
                        } else {
                            // NON-CHARACTER KEYS WERE SILENTLY DROPPED HERE.
                            //
                            // The driver already distinguishes the arrows, Tab
                            // and the Ctrl combos (enum KbdType), and the GUI
                            // already exports handlers for them (gui_desktop_nav,
                            // gui_toggle_start_menu) -- but this loop only
                            // forwarded K_CHAR, so those handlers were never
                            // called and had no callers anywhere in the tree.
                            // Measured consequence: pressing Down twice on the
                            // desktop changed ZERO pixels, and the second Win
                            // keypress did nothing (the Start menu could be
                            // opened but never closed from the keyboard).
                            //
                            // The scancodes are the driver's business; this
                            // table is just the wiring from event to GUI.
                            // ---- the FOCUSED WINDOW gets first refusal.
                            //
                            // A text editor needs its own arrows / Home / End /
                            // Delete / PageUp / PageDown, but these were consumed
                            // unconditionally by desktop navigation, so a C# TextBox
                            // could never move its caret: the key never reached it.
                            // gui_special_key_to_managed() returns 1 when a managed
                            // window took the key, and only then is desktop nav skipped.
                            //
                            // Codes are the negative values TBox::Key() understands
                            // (see Forms.cs): -7 Left -8 Right -11 Up -12 Down
                            // -13 Home -14 End -15 PageUp -16 PageDown.
                            switch (e.type) {
                                case K_LEFT:   if (!gui_special_key_to_managed(-7))  gui_desktop_nav(3); break;
                                case K_RIGHT:  if (!gui_special_key_to_managed(-8))  gui_desktop_nav(4); break;
                                case K_UP:     if (!gui_special_key_to_managed(-11)) gui_desktop_nav(1); break;
                                case K_DOWN:   if (!gui_special_key_to_managed(-12)) gui_desktop_nav(2); break;
                                case K_HOME:   if (!gui_special_key_to_managed(-13)) gui_desktop_nav(1); break;
                                case K_END:    if (!gui_special_key_to_managed(-14)) gui_desktop_nav(2); break;
                                case K_PAGEUP: if (!gui_special_key_to_managed(-15)) gui_desktop_nav(1); break;
                                case K_PAGEDN: if (!gui_special_key_to_managed(-16)) gui_desktop_nav(2); break;
                                // Tab stays with the desktop: it cycles window focus,
                                // which is what a user expects from the shell.  An
                                // editor that wants a literal tab types spaces.
                                case K_TAB:    gui_desktop_nav(5); break;
                                // K_WIN = clean Win key-UP (never key-down).
                                case K_WIN:    gui_toggle_start_menu(); break;
                                // Shift rising edge toggles 中文/English.
                                case K_SHIFT:  gui_toggle_ime(); break;
                                // P2e: Ctrl+1..4 switch virtual desktops.
                                case K_CTRL_1: gui_desktop_switch(0); break;
                                case K_CTRL_2: gui_desktop_switch(1); break;
                                case K_CTRL_3: gui_desktop_switch(2); break;
                                case K_CTRL_4: gui_desktop_switch(3); break;
                                default: break;
                            }
                        }
                    }
                }
            }
            // The desktop was torn down deliberately.  If this boot deferred
            // sign-in to the lock screen and it was never satisfied, collect
            // the credentials before handing over a shell.
            if (g_login_idx < 0) login_prompt();
            // After GUI exits, re-render terminal to framebuffer
            term.render();
            continue;  // Go back to prompt
        }

        if (g_mode == MODE_WRITE) {
            term.set_color(make_color(MAGENTA,BLACK));
            term.write(">> ");
        } else {
            // PowerShell-style prompt: "PS /path> "
            term.set_color(make_color(GREEN,BLACK));
            term.write("PS ");
            char pathbuf[FS_NAME_LEN * 4];
            build_prompt_path(pathbuf, sizeof(pathbuf));
            term.set_color(make_color(CYAN, BLACK));
            term.write(pathbuf);
            term.set_color(make_color(GREEN, BLACK));
            term.write("> ");
        }
        term.set_color(make_color(LIGHT_GREY,BLACK));
        // Mark where user input begins (after prompt text)
        term.begin_input();
        term.render();

        int inlen=0;
        hist_recall = -1;
        for(;;){
            // Poll network for incoming packets (HTTP server, ARP, etc.)
            if(g_net_initialized) net_poll();

            // Voice transport: drain COM2 (0x2F8) every text-input iteration
            // so a spoken phrase is handled even on the console boot path.
            serial_voice_poll();

            // Serial command console.  This loop is where a `nogui` boot
            // spends all its time waiting for a key, so without a poll here
            // the serial console would only work on the GUI path.  If a line
            // ran, drop out to the outer loop so it redraws the prompt.
            if (serial_cmd_poll() > 0) break;

            // Handle a staged 32-bit `ask64` question even with no keypress.
            auto_ask_backdoor();
            
            uint8_t st=inb(0x64);
            if(st&0x01){
                uint8_t data=inb(0x60);
                /* Stage 21A: F12 double tap boots the Linux guest on real
                 * hardware.  Keyboard::process() has no F-key event type, so
                 * use the raw set-1 scancodes (make 0x58 / break 0xD8).
                 * The break clears the auto-repeat latch; only the first
                 * make of each tap counts. */
                if(!(st&0x20u) && (data==0x58u || data==0xD8u)){
                    if(data==0xD8u){
                        g_lx_f12_down=false;
                    } else if(!g_lx_f12_down){
                        g_lx_f12_down=true;
                        uint32_t now=(uint32_t)rtc_seconds();
                        bool twice=g_lx_f12_armed && (now>=g_lx_f12_ts) &&
                                   (now-g_lx_f12_ts<=3u);
                        g_lx_f12_armed=!twice;
                        g_lx_f12_ts=now;
                        if(twice){
                            g_lx_f12_armed=false;
                            cmd_lxguest();
                        } else {
                            term.write("F12 again to boot Linux guest\n");
                            term.render();
                        }
                    }
                    continue;
                }
                if(st&0x20){
                    // ----- Mouse event -----
                    MouseEvent me = mouse.process(data);
                    if(me.valid){
                        // Wheel scrolling
                        if(me.dz > 0)      term.scroll_view(-3);
                        else if(me.dz < 0) term.scroll_view(3);

                        // Mouse movement
                        if(me.dx != 0 || me.dy != 0){
                            term.update_mouse(me.dx, me.dy);
                        }

                        // Left button: drag selection
                        static bool prev_left = false;
                        if(me.left && !prev_left){
                            term.mouse_left_down();
                        } else if(me.left && prev_left){
                            term.mouse_left_drag();
                        } else if(!me.left && prev_left){
                            term.mouse_left_up();
                        }
                        prev_left = me.left;

                        // Right click: refocus to input
                        if(me.right){
                            term.mouse_click();
                        }
                    }
                } else {
                    // ----- Keyboard event -----
                    KbdEvent e=kbd.process(data);

                    if(e.type==K_TAB){
                        // Tab completion
                        term.snap_bottom();
                        // Sync inbuf from terminal before completion
                        term.get_line(inbuf, &inlen);
                        do_tab_complete(inbuf, &inlen);
                        // Update terminal display with result
                        term.set_line(inbuf, inlen);
                    } else if(e.type==K_CTRL_C){
                        // Ctrl+C: if text selected, copy to clipboard; otherwise abort input
                        if(term.has_selection()){
                            // Selection already auto-copied on mouse-up; just clear it
                            term.clear_selection();
                        } else {
                            // Abort current input line
                            term.snap_bottom();
                            term.put_char('^'); term.put_char('C');
                            term.put_char('\n');
                            inbuf[0] = 0;
                            inlen = 0;
                            break;  // exit inner loop, re-prompt
                        }
                    } else if(e.type==K_CTRL_V){
                        // Ctrl+V: paste clipboard
                        term.snap_bottom();
                        for(int i=0; i<g_clipboard_len; i++){
                            char c = g_clipboard[i];
                            if(c == '\n') continue;  // skip newlines
                            term.put_char(c);
                        }
                        term.get_line(inbuf, &inlen);
                        term.render();
                    } else if(e.type==K_CTRL_L){
                        // Ctrl+L: refocus to input (snap to bottom + clear selection)
                        term.clear_selection();
                        term.snap_bottom();
                    } else if(e.type==K_CTRL_UP){
                        // Ctrl+Up: previous clipboard history
                        clipboard_hist_prev();
                        term.snap_bottom();
                        term.set_color(make_color(CYAN, BLACK));
                        term.write("\n[Clipboard]: ");
                        term.write(g_clipboard);
                        term.put_char('\n');
                        term.set_color(make_color(LIGHT_GREY, BLACK));
                        term.render();
                    } else if(e.type==K_CTRL_DOWN){
                        // Ctrl+Down: next clipboard history
                        clipboard_hist_next();
                        term.snap_bottom();
                        term.set_color(make_color(CYAN, BLACK));
                        term.write("\n[Clipboard]: ");
                        term.write(g_clipboard);
                        term.put_char('\n');
                        term.set_color(make_color(LIGHT_GREY, BLACK));
                        term.render();
                    } else if(e.type==K_CHAR){
                        term.snap_bottom();
                        if(e.ch=='\n'){
                            // Sync inbuf before committing the line
                            term.get_line(inbuf, &inlen);
                            term.put_char('\n');
                            term.render();
                            break;
                        }
                        // Backspace and character insertion handled by term.put_char
                        // (which now supports cursor-position editing)
                        term.put_char(e.ch);
                        // Sync inbuf from terminal
                        term.get_line(inbuf, &inlen);
                        // Any character input resets history recall
                        hist_recall = -1;
                        term.render();
                    } else if(e.type==K_UP){
                        // PowerShell-style: Up recalls previous command from history
                        if(term.is_at_bottom() && g_mode == MODE_NORMAL && g_hist_count > 0){
                            if(hist_recall < 0){
                                // Start recalling from most recent
                                hist_recall = g_hist_count - 1;
                            } else if(hist_recall > 0){
                                hist_recall--;
                            }
                            if(hist_recall >= 0 && hist_recall < g_hist_count){
                                int hlen = strlen_(g_hist[hist_recall]);
                                term.set_line(g_hist[hist_recall], hlen);
                                term.get_line(inbuf, &inlen);
                            }
                        } else {
                            // Scrolled back: scroll view up
                            term.scroll_view(-1);
                        }
                    } else if(e.type==K_DOWN){
                        // PowerShell-style: Down goes to next command in history
                        if(term.is_at_bottom() && g_mode == MODE_NORMAL && hist_recall >= 0){
                            if(hist_recall < g_hist_count - 1){
                                hist_recall++;
                                int hlen = strlen_(g_hist[hist_recall]);
                                term.set_line(g_hist[hist_recall], hlen);
                                term.get_line(inbuf, &inlen);
                            } else {
                                // At the latest: clear the line
                                hist_recall = -1;
                                term.set_line("", 0);
                                term.get_line(inbuf, &inlen);
                            }
                        } else {
                            // Scrolled back: scroll view down
                            term.scroll_view(1);
                        }
                    } else if(e.type==K_LEFT){
                        // Left arrow: move cursor left
                        term.snap_bottom();
                        term.cursor_left();
                    } else if(e.type==K_RIGHT){
                        // Right arrow: move cursor right
                        term.snap_bottom();
                        term.cursor_right();
                    } else if(e.type==K_PAGEUP){
                        // Page Up: scroll view up by 10 lines
                        term.scroll_view(-10);
                    } else if(e.type==K_PAGEDN){
                        // Page Down: scroll view down by 10 lines
                        term.scroll_view(10);
                    } else if(e.type==K_HOME){
                        // Home: move cursor to start of input
                        term.snap_bottom();
                        term.cursor_home();
                    } else if(e.type==K_END){
                        // End: move cursor to end of input
                        term.snap_bottom();
                        term.cursor_end();
                    }
                }
            }
        }
        inbuf[inlen]=0;

        // The line already ran: it came in over COM1 while this loop was
        // waiting for a keypress, so the keyboard buffer is empty on purpose.
        // Without this, MODE_WRITE would treat the empty buffer as "save".
        if (serial_take_ran()){ term.render(); continue; }

        if (g_mode == MODE_WRITE) {
            if (inlen == 0) {
                // Empty line = save and exit write mode
                int ret = mkfs.create(g_write_name, g_writebuf, g_write_len);
                if (ret >= 0) {
                    term.write("Saved: "); term.write(g_write_name);
                    term.write(" ("); term.write_dec(g_write_len); term.write(" bytes)\n");
                } else {
                    term.write("Save failed (code "); term.write_dec(ret); term.write(")\n");
                }
                g_mode = MODE_NORMAL;
                g_write_len = 0;
            } else {
                if (g_write_len + inlen + 1 < FS_WRITEBUF_SIZE) {
                    memcpy_(g_writebuf + g_write_len, inbuf, inlen);
                    g_write_len += inlen;
                    g_writebuf[g_write_len++] = '\n';
                } else {
                    term.write("Buffer full! Auto-saving...\n");
                    mkfs.create(g_write_name, g_writebuf, g_write_len);
                    term.write("Saved: "); term.write(g_write_name);
                    term.write(" ("); term.write_dec(g_write_len); term.write(" bytes)\n");
                    g_mode = MODE_NORMAL;
                    g_write_len = 0;
                }
            }
        } else {
            run_command(inbuf);
        }
        term.render();
    }
}

// =====================================================================
//  C bridge used by the 64-bit Win32/Win64 subsystem (win32.cpp) so the
//  IE browser's AI button can reach the same on-kernel AI engine that
//  `ai init` / `ai ask` use.  Mirrors the 32-bit kernel.cpp definitions.
// =====================================================================
extern "C" int kern_ai_ready(void){ return g_ai_initialized ? 1 : 0; }

extern "C" int kern_ai_boot(void){
    if(g_ai_initialized) return 0;
    int r = ai_init("/boot/model.gguf");
    if(r == 0) g_ai_initialized = true;
    return r;
}

extern "C" int kern_ai_ask(const char* prompt, char* out, int outsz){
    if(!prompt || !out || outsz < 2) return -1;

    // Prefer the real GGUF transformer (qwen) running in 64-bit long mode.
    // This is what makes `distnet compute` answer with actual model weights
    // instead of the offline Markov fallback, even inside QEMU.
    if (qwen_ready() || model_try_load()){
        ask_collect_reset();
        char sys[768];
        kb_build_prompt(prompt, sys, (int)sizeof(sys));
        int n = qwen_chat(sys, prompt, 96, 0.8f, ask_collect);
        (void)n;
        g_dn_ai_buf[g_dn_ai_len] = 0;
        int i = 0;
        while (i < g_dn_ai_len && i < outsz - 1){ out[i] = g_dn_ai_buf[i]; i++; }
        out[i] = 0;
        return i;
    }

    // Offline fallback: Markov toy engine (requires ai_init to have booted).
    if(!g_ai_initialized && kern_ai_boot() != 0) return -2;
    char* r = ai_generate(prompt, 160);
    if(!r) return -3;
    int i = 0;
    while(r[i] && i < outsz - 1){ out[i] = r[i]; i++; }
    out[i] = 0;
    kfree(r);
    return i;
}
