#!/usr/bin/env python3
"""One-shot patcher: move the model probe onto the headless path too."""
import io, sys, os

PATH = os.path.join(os.path.dirname(__file__), '..', '.attic64', 'kernel64.cpp')
src = io.open(PATH, 'r', encoding='utf-8', newline='').read()

def sub(old, new, tag):
    global src
    o = old.replace('\n', '\r\n')
    n = new.replace('\n', '\r\n')
    if o not in src:
        print('MISS  %s' % tag); sys.exit(2)
    if src.count(o) != 1:
        print('DUP(%d) %s' % (src.count(o), tag)); sys.exit(3)
    src = src.replace(o, n)
    print('OK    %s' % tag)

# --- forward declaration (model_autotest lives far below, next to the loader)
sub(
"""// Not static: keeping external linkage means GCC never emits
// -Wunused-function for this code at stage 0 (acceptance: zero warnings).
void headless_run(){""",
"""// Defined far below, next to model_try_load().  It has to be visible here:
// the headless path must probe the model descriptor too, otherwise the
// headless boot would never report where the weights live.
static void model_autotest(void);

// Not static: keeping external linkage means GCC never emits
// -Wunused-function for this code at stage 0 (acceptance: zero warnings).
void headless_run(){""",
'model_autotest forward decl')

# --- headless path calls it, right after the OS API self-tests --------------
sub(
"""    serial_puts("[KERNEL] OS API self-tests done (headless)\\n");
    if (NEX_HEADLESS_STAGE >= 2){""",
"""    serial_puts("[KERNEL] OS API self-tests done (headless)\\n");
    // The model descriptor lives on the DATA disk, so the headless boot has
    // to probe it too -- otherwise nothing would ever report where the
    // weights are, and NEX_MODEL_LAZY=0 would never load them.
    model_autotest();
    if (NEX_HEADLESS_STAGE >= 2){""",
'headless_run calls model_autotest')

# --- the shared implementation, right after model_try_load ------------------
sub(
"""static void auto_ask_backdoor(void){""",
"""// Report where the model weights live and, unless NEX_MODEL_LAZY says
// otherwise, pull them in and run one real inference.
//
// The weights are NOT in the system image any more: they sit on the data
// disk (IDE secondary) behind a NEXMODL2 descriptor.  Booting therefore only
// PRINTS the descriptor; loading 379 MiB into ring0 is an explicit
// 'model load' away.  NEX_MODEL_LAZY=0 restores the old "load and infer
// during boot" behaviour, which is how the externalised data-disk read path
// gets regression-tested.
static void model_autotest(void){
    serial_puts("[AUTOTEST] probing model descriptor...\\n");
    struct ModelDesc md;
    if (!model_locate(&md)){
        serial_puts("[AUTOTEST] no model descriptor found (system image ships without weights).\\n");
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
    serial_puts("\\n");
#if NEX_MODEL_LAZY
    serial_puts("[AUTOTEST] lazy: weights stay on disk; use 'model load'.\\n");
#else
    serial_puts("[AUTOTEST] NEX_MODEL_LAZY=0 -> loading model now...\\n");
    if (model_try_load()) {
        serial_puts("[AUTOTEST] model loaded; real inference (DeepSeek)...\\n");
        qwen_generate("DeepSeek is which company?", 96, 0.8f, ask_emit);
        serial_puts("\\n[AUTOTEST] inference done.\\n");
    } else {
        serial_puts("[AUTOTEST] model load or inference FAILED.\\n");
    }
#endif
}

static void auto_ask_backdoor(void){""",
'model_autotest implementation')

# --- kmain64 AUTOTEST now just calls the shared function -------------------
sub(
"""    serial_puts("[AUTOTEST] probing model descriptor...\\n");
    {
        struct ModelDesc md;
        if (model_locate(&md)) {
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
            serial_puts("\\n");
#if NEX_MODEL_LAZY
            serial_puts("[AUTOTEST] lazy: weights stay on disk; use 'model load'.\\n");
#else
            serial_puts("[AUTOTEST] NEX_MODEL_LAZY=0 -> loading model now...\\n");
            if (model_try_load()) {
                serial_puts("[AUTOTEST] model loaded; real inference (DeepSeek)...\\n");
                qwen_generate("DeepSeek is which company?", 96, 0.8f, ask_emit);
                serial_puts("\\n[AUTOTEST] inference done.\\n");
            } else {
                serial_puts("[AUTOTEST] model load or inference FAILED.\\n");
            }
#endif
        } else {
            serial_puts("[AUTOTEST] no model descriptor found (system image ships without weights).\\n");
        }
    }""",
"""    model_autotest();""",
'kmain64 AUTOTEST -> model_autotest()')

io.open(PATH, 'w', encoding='utf-8', newline='').write(src)
print('written: %s (%d bytes)' % (PATH, len(src)))
