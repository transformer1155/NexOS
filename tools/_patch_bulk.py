#!/usr/bin/env python3
"""One-shot patcher: validate the multi-sector fast path before trusting it.

VirtualBox's PIIX3 mangles a count>1 READ SECTORS on the secondary channel:
the first sector comes back correctly and the rest is garbage.  The old
probe only checked the GGUF magic in sector 0, so it happily accepted the
broken fast path and fed 379 MiB of partly-garbage to the GGUF parser.

The fix: read the first sectors with the PROVEN single-sector path (the one
SFS uses), read the SAME sectors again with one multi-sector command, and
compare byte for byte.  The fast path is used only if it matches.
"""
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

sub(
"""    uint64_t sectors = (d->size + 511) / 512;
    uint64_t i = 0;
    bool bulk = false;

    if (sectors >= 2){
        uint8_t probe[8 * 512];
        uint32_t want = (uint32_t)(sectors < 8 ? sectors : 8);
        if (ata_read_multi_drive(d->io_base, d->drive, (uint32_t)d->start_lba,
                                 (uint8_t)want, (uint16_t*)probe)
            && probe[0]=='G' && probe[1]=='G' && probe[2]=='U' && probe[3]=='F'){
            bulk = true;
            memcpy_(dst, probe, (int)(want * 512));
            i = want;
            serial_puts("[MDL] multi-sector PIO works -> bulk mode\\n");
        } else {
            serial_puts("[MDL] multi-sector probe failed -> single-sector PIO\\n");
            ata_soft_reset_base(d->io_base);
        }
    }
""",
"""    uint64_t sectors = (d->size + 511) / 512;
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
                serial_puts("[MDL] multi-sector PIO verified against single-sector -> bulk mode\\n");
            } else {
                serial_puts("[MDL] multi-sector PIO MISMATCH vs single-sector -> single-sector PIO\\n");
                ata_soft_reset_base(d->io_base);
            }
        } else {
            serial_puts("[MDL] reference read failed -> single-sector PIO\\n");
            ata_soft_reset_base(d->io_base);
        }
    }
    if (have_ref && !bulk){
        memcpy_(dst, ref, (int)(want * 512));
        i = want;
    }
""",
'validated bulk probe')

# The CRC gate becomes fatal: after the validated probe it must match, and a
# mismatch means the payload is not what the descriptor promised.
sub(
"""    if (d->crc32 != 0){
        uint32_t n = (d->size < 4096) ? (uint32_t)d->size : 4096u;
        uint32_t c = crc32_bytes(dst, n);
        if (c != d->crc32){
            serial_puts("[MDL] WARNING: head CRC mismatch (want ");
            serial_puthex((uint8_t)(d->crc32 >> 24)); serial_puthex((uint8_t)(d->crc32 >> 16));
            serial_puthex((uint8_t)(d->crc32 >> 8));  serial_puthex((uint8_t)(d->crc32));
            serial_puts(", got ");
            serial_puthex((uint8_t)(c >> 24)); serial_puthex((uint8_t)(c >> 16));
            serial_puthex((uint8_t)(c >> 8));  serial_puthex((uint8_t)(c));
            serial_puts(")\\n");
        }
    }""",
"""    if (d->crc32 != 0){
        uint32_t n = (d->size < 4096) ? (uint32_t)d->size : 4096u;
        uint32_t c = crc32_bytes(dst, n);
        if (c != d->crc32){
            serial_puts("[MDL] FATAL: head CRC mismatch (want ");
            serial_puthex((uint8_t)(d->crc32 >> 24)); serial_puthex((uint8_t)(d->crc32 >> 16));
            serial_puthex((uint8_t)(d->crc32 >> 8));  serial_puthex((uint8_t)(d->crc32));
            serial_puts(", got ");
            serial_puthex((uint8_t)(c >> 24)); serial_puthex((uint8_t)(c >> 16));
            serial_puthex((uint8_t)(c >> 8));  serial_puthex((uint8_t)(c));
            serial_puts(") -- the payload on disk is not what the descriptor promised\\n");
            big_free(dst, (uint32_t)alloc);
            return 0;
        }
        serial_puts("[MDL] head CRC OK\\n");
    }""",
'CRC gate becomes fatal')

io.open(PATH, 'w', encoding='utf-8', newline='').write(src)
print('written: %s (%d bytes)' % (PATH, len(src)))
